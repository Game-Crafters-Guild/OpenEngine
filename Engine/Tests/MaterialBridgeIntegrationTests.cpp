// Integration tests for Material registration and end-to-end
// model material conversion -> registration -> draw pipeline.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "AssetCore/AssetEvents.h"
#include "Assets/AssetManager.h"
#include "AssetCore/AssetTypes.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialCompiler.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSsboLayout.h"
#include "Engine/Rendering/MaterialVertexAnimation.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/RenderServices.h"
#include "FarRepresentation/FarCapturePass.h"
#include "HeldPipelineBuilds.h"
#include "SceneDrawWarm.h"
#include "Engine/Rendering/SceneProbeRecaptureSchedule.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineCache.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector3.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Engine/Rendering/ShaderCompilationCache.h"
#include "Engine/Rendering/ShaderGraphMaterial.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "SceneLoadTrackerTestAccess.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;

#include "EngineLogCapture.h"
#include "SharedHeadlessDevice.h"
#include "StagedTestPaths.h"
#include "TestTempDir.h"
#include "Rendering/Materials/LegacyMaterialLanes.h"

class MaterialBridgeIntegrationTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_device = SharedHeadlessDevice();
        if (!m_device)
            GTEST_SKIP() << "No Vulkan device available";
        m_rs = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_rs->Initialize(m_device));
    }

    void TearDown() override
    {
        if (m_rs)
            m_rs->Shutdown();
    }

    IDevice* m_device = nullptr;
    std::unique_ptr<RenderServices> m_rs;
};

// A document naming a vertex modifier must leave the key carrying exactly one modifier keyword,
// INCLUDING in this harness, which builds RenderServices without an EngineCore and so never warms
// the material build context. The derivation runs for that context's populating side effect rather
// than behind it: gated on readiness, a cold context yields NEITHER bit, and MaterialDepthClassify
// / DepthDrawRecorder / RenderExtractionSystem all branch on
// HasVertexMod || HasVertexOutputMod — a modifier material would batch as unmodified geometry.
TEST_F(MaterialBridgeIntegrationTest, VertexModifierDocumentAlwaysCarriesOneModifierKeyword)
{
    MaterialDocument doc{};
    doc.materialName = "ColdContextModifier";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    doc.vertexModifier = "VertexModifiers/ez_tree_wind.glsl";

    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);

    const MaterialKeyword kw = mat->GetVariantKey().materialKeywords;
    const bool simple = HasKeyword(kw, MaterialKeyword::HasVertexMod);
    const bool extended = HasKeyword(kw, MaterialKeyword::HasVertexOutputMod);
    EXPECT_TRUE(simple || extended) << "a modifier document produced a key with neither form";
    EXPECT_FALSE(simple && extended) << "both modifier defines would co-emit into one variant";
}

using GameEngine::Testing::HeldPipelineBuilds;

// ---- Real shader compilation integration tests ----
// These tests inject real shader paths via SetMaterialBuildContext so
// CompileMaterialPipeline compiles actual GLSL through shaderc.


class MaterialPipelineCompilationTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_shaderDir = GameEngine::TestPaths::StagedRenderingShadersDir();
        if (!std::filesystem::exists(m_shaderDir))
            GTEST_SKIP() << "Staged shader directory not found: " << m_shaderDir.string();

        // A device of its own: the tests assert on the device's warm pipelines.
        m_device = MakeHeadlessDevice();
        if (!m_device)
            GTEST_SKIP() << "No Vulkan device available";
        m_rs = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_rs->Initialize(m_device.get()));

        // Inject real shader paths so CompileMaterialPipeline uses actual GLSL.
        MaterialBuildContext ctx{};
        ctx.AdapterShaderDir = m_shaderDir;
        ctx.CacheRoot = std::filesystem::temp_directory_path() / "ge_test_shader_cache";
        ctx.IncludeDirs = {m_shaderDir};
        m_rs->Materials().SetMaterialBuildContext(ctx);
    }

    void TearDown() override
    {
        if (m_rs)
            m_rs->Shutdown();
        if (m_device)
            m_device->Shutdown();
    }

    // A surface shader at `path` whose base color is `colorExpr`, a vec3 expression.
    static void WriteSurface(const std::filesystem::path& path, const char* colorExpr)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good()) << "could not open " << path.string();
        out << "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
               "    SurfaceOutput o = DefaultSurfaceOutput();\n"
               "    o.baseColor = "
            << colorExpr
            << ";\n"
               "    return o;\n"
               "}\n";
    }

    // A StandardPBR material named `name` on `surface`, registered: it has its graphics pipeline.
    Material* RegisterOn(const char* name, const char* surface)
    {
        MaterialDocument doc{};
        doc.materialName = name;
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = surface;
        Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
        EXPECT_NE(mat, nullptr);
        EXPECT_TRUE(mat && mat->GetGraphicsPipelineId().IsValid());
        return mat;
    }

    // The include `path`, defining `float function()` to return `value`. Values of one length write
    // files of one length, so only the content tells two versions apart.
    static void WriteProbeInclude(const std::filesystem::path& path, const char* function, const char* value)
    {
        std::ofstream(path, std::ios::binary) << "float " << function << "() { return " << value << "; }\n";
    }

    // A fragment program `name` in `root`, an inline source that includes `include` and outputs
    // `function()`.
    static ShaderProgramCompileRequest ProbeProgramRequest(const std::filesystem::path& root, const char* name,
                                                           const char* include, const char* function)
    {
        ShaderProgramCompileRequest request{};
        request.debugName = name;
        request.baseDirectory = root;
        request.cacheRoot = root / "Cache";
        ShaderStageCompileSpec stage{};
        stage.stage = "fs";
        stage.sourcePath = root / (std::string(name) + ".frag");
        stage.inlineSource = std::string("#version 450\n#include \"") + include +
                             "\"\nlayout(location = 0) out vec4 oColor;\nvoid main() { oColor = vec4(" + function +
                             "()); }\n";
        request.stages.push_back(stage);
        return request;
    }

    // The program `request` compiled to the cache; a failure fails the test.
    static ShaderProgramCompileResult CompileProgram(const ShaderProgramCompileRequest& request)
    {
        ShaderProgramCompileResult result{};
        std::string error;
        EXPECT_TRUE(ShaderCompileService::CompileProgramToCache(request, ShaderSourceKind::SpirV, result, &error))
            << error;
        return result;
    }

    std::filesystem::path m_shaderDir;
    std::unique_ptr<IDevice> m_device;
    std::unique_ptr<RenderServices> m_rs;
};

// A tag-block shader-graph surface flows through the same compile pipeline as a
// hand-authored one: PrepareMaterialDocumentForShaderPackage materializes the
// graph under CacheRoot/Generated (derived data, never beside the .material) and
// repoints surfaceShader at it; BuildMaterialToShaderPackage then compiles the
// materialized EvaluateSurface to SPIR-V like any other surface.
TEST_F(MaterialPipelineCompilationTest, ShaderGraphSurface_MaterializesUnderCacheRootAndCompiles)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_sg_materialize_" +
         std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot);

    // Minimal @sg-* tag-block graph. The tag block is authoritative; the body is
    // regenerated from the tags when the surface is materialized. The authored
    // body carries no #include lines, so it does not read as already-materialized.
    {
        std::ofstream out(projectRoot / "mini_graph.glsl", std::ios::binary);
        out << "// Auto-generated. The @sg-* tag block is authoritative.\n"
               "//\n"
               "// @sg-graph     MiniGraph\n"
               "// @sg-version   1\n"
               "// @sg-stage     surface\n"
               "// @sg-lighting  StandardPBR\n"
               "//\n"
               "// @sg-node      node_color   type=ColorConstant  pos=(120,140)  r=0.5 g=0.25 b=0.125\n"
               "// @sg-node      node_output  type=SurfaceOutput  pos=(600,140)\n"
               "//\n"
               "// @sg-edge      node_color.value -> node_output.BaseColor\n"
               "\n"
               "SurfaceOutput EvaluateSurface(SurfaceInput sIn)\n"
               "{\n"
               "    SurfaceOutput o = DefaultSurfaceOutput();\n"
               "    return o;\n"
               "}\n";
    }

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    ctx.AssetSourceRoots = {{"project", projectRoot}};

    MaterialDocument doc{};
    doc.materialName = "GraphMini";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "mini_graph.glsl"; // sibling of the .material
    ASSERT_EQ(doc.schemaVersion, 3);

    const fs::path materialPath = projectRoot / "mini_graph.material";
    std::vector<std::string> errors;
    ASSERT_TRUE(PrepareMaterialDocumentForShaderPackage(doc, materialPath, ctx, errors))
        << (errors.empty() ? std::string("(no errors reported)") : errors.front());

    // The materialized surface: absolute path, under CacheRoot/Generated, carrying
    // the regenerated EvaluateSurface body and the authoritative tag block.
    const fs::path materialized(doc.surfaceShader);
    EXPECT_TRUE(materialized.is_absolute());
    ASSERT_TRUE(fs::exists(materialized)) << materialized.generic_string();
    EXPECT_EQ(materialized.parent_path(), ctx.CacheRoot / "Generated")
        << "generated surface must land under CacheRoot/Generated";

    std::ifstream in(materialized, std::ios::binary);
    const std::string materializedText((std::istreambuf_iterator<char>(in)),
                                       std::istreambuf_iterator<char>());
    EXPECT_NE(materializedText.find("SurfaceOutput EvaluateSurface"), std::string::npos);
    EXPECT_NE(materializedText.find("@sg-graph"), std::string::npos);

    const auto result =
        BuildMaterialToShaderPackage(doc, materialPath, "GraphMini", ctx, ShaderSourceKind::SpirV, MaterialKeyword::Instanced);
    for (const auto& e : result.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(result.success);
    ASSERT_NE(result.package, nullptr);
    ASSERT_TRUE(result.package->stageBytes.count("vs"));
    ASSERT_TRUE(result.package->stageBytes.count("fs"));
    EXPECT_FALSE(result.package->stageBytes.at("vs").empty());
    const auto& fsBytes = result.package->stageBytes.at("fs");
    ASSERT_FALSE(fsBytes.empty());

    // shaderc runs at optimization level zero, so OpName debug names survive: the
    // fragment SPIR-V still carries the graph's EvaluateSurface function name.
    const std::string needle = "EvaluateSurface";
    EXPECT_NE(std::search(fsBytes.begin(), fsBytes.end(), needle.begin(), needle.end()),
              fsBytes.end())
        << "fragment SPIR-V should carry the EvaluateSurface name (OpName debug info)";

    // Reflected meta covers both compiled stages.
    EXPECT_TRUE(result.package->meta.Stages.count("vs"));
    EXPECT_TRUE(result.package->meta.Stages.count("fs"));

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// ---- Converted Unity shader graphs.
//
// The Unity importer emits SG v2 tag blocks in a specific shape: parameter nodes
// carrying slot/swizzle for semantic material fields, textures as `tex` pin
// defaults naming canonical slots, vec4 colour math lowered into a vec3 node plus
// a scalar alpha node, and vector pin defaults written as GLSL constructors. This
// fixture is that shape, authored here rather than copied from a vendor asset
// (real .shadergraph files are licensed content). If the emitter and the engine
// ever disagree about the grammar, this fails before anyone opens the editor.

namespace
{
const char* kConvertedGraphSource = R"(// Converted from a Unity .shadergraph by the engine's Unity importer.
// The @sg-* tag block is authoritative; the body is regenerated on save.
//
// @sg-graph     ConvertedBasic
// @sg-version   1
// @sg-stage     surface
// @sg-lighting  StandardPBR
// @sg-property  uBaseColor vec4 default=1, 1, 1, 1 public=true
// @sg-texture   albedoMap "" hint=srgb
// @sg-texture   emissiveMap "" hint=srgb
// @sg-texture   normalMap "" hint=linear
//
// @sg-node      n_albedo   type=SampleTexture2D pos=(-1569,-152) tex=albedoMap
// @sg-node      n_basergb  type=Vec3Parameter   pos=(-1377,-34) slot=0 swizzle=xyz variableName=uBaseColor
// @sg-node      n_basea    type=FloatParameter  pos=(-1377,106) slot=0 component=w variableName=uBaseColor
// @sg-node      n_tint     type=VectorMultiply  pos=(-1230,-152)
// @sg-node      n_tinta    type=Multiply        pos=(-1230,-12)
// @sg-node      n_emis     type=SampleTexture2D pos=(-1550,324) tex=emissiveMap
// @sg-node      n_emiscol  type=ColorConstant   pos=(-1510,606) r=0.5 g=0.25 b=0.125
// @sg-node      n_emismul  type=VectorMultiply  pos=(-1308,473)
// @sg-node      n_enable   type=FloatConstant   pos=(-1340,360) value=1
// @sg-node      n_branch   type=ColorMix        pos=(-1139,325) a=vec3(0.0)
// @sg-node      n_rough    type=FloatParameter  pos=(-169,402) slot=1 component=y variableName=roughness
// @sg-node      n_metal    type=FloatParameter  pos=(-145,525) slot=1 component=x variableName=metallic
// @sg-node      n_nrm      type=SampleTexture2D pos=(-1520,824) tex=normalMap
// @sg-node      n_nrmamt   type=FloatConstant   pos=(-1313,898) value=0.75
// @sg-node      n_nrmstr   type=NormalStrength  pos=(-1139,824)
// @sg-node      surface_out type=SurfaceOutput  pos=(640,0)
// @sg-edge      n_albedo.rgb -> n_tint.a
// @sg-edge      n_basergb.value -> n_tint.b
// @sg-edge      n_tint.result -> surface_out.BaseColor
// @sg-edge      n_albedo.a -> n_tinta.a
// @sg-edge      n_basea.value -> n_tinta.b
// @sg-edge      n_tinta.result -> surface_out.Opacity
// @sg-edge      n_emis.rgb -> n_emismul.a
// @sg-edge      n_emiscol.value -> n_emismul.b
// @sg-edge      n_emismul.result -> n_branch.b
// @sg-edge      n_enable.value -> n_branch.weight
// @sg-edge      n_branch.result -> surface_out.Emissive
// @sg-edge      n_rough.value -> surface_out.Roughness
// @sg-edge      n_metal.value -> surface_out.Metallic
// @sg-edge      n_nrm.rgb -> n_nrmstr.value
// @sg-edge      n_nrmamt.value -> n_nrmstr.strength
// @sg-edge      n_nrmstr.result -> surface_out.Normal
)";
} // namespace

TEST_F(MaterialPipelineCompilationTest, ConvertedUnityGraphShape_MaterializesAndCompilesToSpirV)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_sg_converted_" +
         std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot);
    {
        std::ofstream out(projectRoot / "converted_graph.glsl", std::ios::binary);
        out << kConvertedGraphSource;
    }

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    ctx.AssetSourceRoots = {{"project", projectRoot}};

    MaterialDocument doc{};
    doc.materialName = "ConvertedBasic";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "converted_graph.glsl";

    const fs::path materialPath = projectRoot / "converted_graph.material";
    std::vector<std::string> errors;
    ASSERT_TRUE(PrepareMaterialDocumentForShaderPackage(doc, materialPath, ctx, errors))
        << (errors.empty() ? std::string("(no errors reported)") : errors.front());

    const fs::path materialized(doc.surfaceShader);
    ASSERT_TRUE(fs::exists(materialized)) << materialized.generic_string();
    std::ifstream in(materialized, std::ios::binary);
    const std::string materializedText((std::istreambuf_iterator<char>(in)),
                                       std::istreambuf_iterator<char>());
    std::cout << "[converted graph] materialized surface:\n" << materializedText << "\n";

    // Each sampler must keep its own slot: a texture landing on the wrong pin makes
    // the compiler fall back to albedoMap for every sample.
    EXPECT_NE(materializedText.find("emissiveMap"), std::string::npos) << materializedText;
    EXPECT_NE(materializedText.find("normalMap"), std::string::npos) << materializedText;
    // The lowered alpha lane and the tangent-space normal both have to survive.
    EXPECT_NE(materializedText.find("o.opacity"), std::string::npos) << materializedText;
    EXPECT_NE(materializedText.find("SG_NormalStrength"), std::string::npos) << materializedText;

    const auto result = BuildMaterialToShaderPackage(doc, materialPath, "ConvertedBasic", ctx, ShaderSourceKind::SpirV,
                                                     MaterialKeyword::Instanced);
    for (const auto& e : result.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(result.success);
    ASSERT_NE(result.package, nullptr);
    ASSERT_TRUE(result.package->stageBytes.count("fs"));
    const auto& fsBytes = result.package->stageBytes.at("fs");
    ASSERT_FALSE(fsBytes.empty());
    const std::string needle = "EvaluateSurface";
    EXPECT_NE(std::search(fsBytes.begin(), fsBytes.end(), needle.begin(), needle.end()),
              fsBytes.end());

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// Unlit material compiles a different shader path successfully.
TEST_F(MaterialPipelineCompilationTest, Unlit_CompilesShaders)
{
    MaterialDocument doc{};
    doc.materialName = "RealUnlit";
    doc.lightingModel = "Unlit";
    doc.surfaceShader = "Surfaces/unlit_solid.glsl";
    doc.properties["baseColor"] = std::vector<float>{0.0f, 1.0f, 0.0f, 1.0f};

    GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);

    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const auto* gd = m_device->LookupGraphicsPipeline(mat->GetGraphicsPipelineId());
    ASSERT_NE(gd, nullptr);
    EXPECT_TRUE(gd->VertexShader && !gd->VertexShader->empty());
    EXPECT_TRUE(gd->PixelShader && !gd->PixelShader->empty());
    EXPECT_NE(mat->GetShaderMeta(), nullptr);
}

// Blend-mode material compiles and gets correct alpha state.
TEST_F(MaterialPipelineCompilationTest, BlendMode_CompilesShaders)
{
    MaterialDocument doc{};
    doc.materialName = "RealBlend";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.alphaMode = MaterialAlphaMode::Blend;
    doc.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 0.5f};

    GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);

    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const auto* gd = m_device->LookupGraphicsPipeline(mat->GetGraphicsPipelineId());
    ASSERT_NE(gd, nullptr);
    EXPECT_TRUE(gd->VertexShader && !gd->VertexShader->empty());
    EXPECT_TRUE(gd->PixelShader && !gd->PixelShader->empty());
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Blend);
    EXPECT_FALSE(gd->DepthStencil.depthWriteEnable)
        << "Blend mode disables depth writes";
}

// With the engine down, CanSubmitAsyncBaseCompile() is false: an Async request compiles inline, so the
// material never stays dark in a headless test, and FlushAsyncMaterialCompiles() is safe with nothing queued.
TEST_F(MaterialPipelineCompilationTest, AsyncRequest_FallsBackToSyncWhenEngineDown_AndFlushIsUsable)
{
    // Flush with nothing outstanding must be a safe no-op (no engine, no submits).
    m_rs->Materials().FlushAsyncMaterialCompiles();

    MaterialDocument doc{};
    doc.materialName = "AsyncFallbackPBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.properties["baseColor"] = std::vector<float>{0.25f, 0.5f, 0.75f, 1.0f};

    // RegisterAndPrewarmMaterial internally requests BaseCompileMode::Async. With
    // the engine down the request degrades to a synchronous compile, so the
    // material is immediately usable — never dark in a headless context.
    const GUID asyncGuid = GUID::Generate();
    Material* asyncMat = m_rs->RegisterAndPrewarmMaterial(asyncGuid, doc);
    ASSERT_NE(asyncMat, nullptr);
    ASSERT_TRUE(asyncMat->GetGraphicsPipelineId().IsValid())
        << "Async request must fall back to a synchronous compile when the job "
           "system is unavailable, so headless/test materials are never left dark";

    // Draining after the fact must not disturb an already-published pipeline.
    const auto beforeFlush = asyncMat->GetGraphicsPipelineId();
    m_rs->Materials().FlushAsyncMaterialCompiles();
    EXPECT_EQ(asyncMat->GetGraphicsPipelineId().Value, beforeFlush.Value)
        << "Flush must leave an already-valid pipeline untouched";

    // Refactor equivalence: the explicit Synchronous path (its InternBaseMaterial-
    // Pipeline assembly was extracted for reuse by the async worker) must still
    // produce an equivalently-usable pipeline — non-empty SPIR-V + shader meta.
    MaterialDocument syncDoc = doc;
    syncDoc.materialName = "SyncPBR";
    const GUID syncGuid = GUID::Generate();
    Material* syncMat = m_rs->Materials().RegisterMaterialFromDocument(
        syncGuid, syncDoc, MaterialKeyword::None,
        MaterialSystem::BaseCompileMode::Synchronous);
    ASSERT_NE(syncMat, nullptr);
    ASSERT_TRUE(syncMat->GetGraphicsPipelineId().IsValid());

    const auto* asyncGd = m_device->LookupGraphicsPipeline(asyncMat->GetGraphicsPipelineId());
    const auto* syncGd = m_device->LookupGraphicsPipeline(syncMat->GetGraphicsPipelineId());
    ASSERT_NE(asyncGd, nullptr);
    ASSERT_NE(syncGd, nullptr);
    EXPECT_TRUE(asyncGd->VertexShader && !asyncGd->VertexShader->empty());
    EXPECT_TRUE(asyncGd->PixelShader && !asyncGd->PixelShader->empty());
    EXPECT_TRUE(syncGd->VertexShader && !syncGd->VertexShader->empty());
    EXPECT_TRUE(syncGd->PixelShader && !syncGd->PixelShader->empty());
    EXPECT_NE(asyncMat->GetShaderMeta(), nullptr);
    EXPECT_NE(syncMat->GetShaderMeta(), nullptr);
}

// Publish-drain guard direction: a stale async base-pipeline publish must never
// overwrite a pipeline that a synchronous (re)compile already made valid while the
// async compile was in flight. Drives the drain via the test seam (no job system).
TEST_F(MaterialPipelineCompilationTest, AsyncPublish_DoesNotClobberValidPipeline)
{
    MaterialDocument doc{};
    doc.materialName = "GuardDir";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc); // sync => valid pid
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const auto realPid = mat->GetGraphicsPipelineId();

    ShaderCacheKey key{};
    key.VariantKey = mat->GetVariantKey();
    key.Source = MakeShaderSourceKey(doc.surfaceShader, "", mat->GetMaterialAssetPath());
    // A different, bogus-but-valid pipeline id: the valid-pipeline guard must skip it.
    m_rs->Materials().EnqueueBasePipelinePublishForTesting(
        guid, Rendering::GraphicsPipelineId{realPid.Value + 100000u}, nullptr, key);
    m_rs->Materials().FlushAsyncMaterialCompiles();

    EXPECT_EQ(mat->GetGraphicsPipelineId().Value, realPid.Value)
        << "a stale async publish must not overwrite an already-valid pipeline";
}

// F1: a base compile that finishes after the material was re-registered with
// different pipeline-affecting state must be discarded (its ShaderCacheKey no
// longer matches the material's live key) and re-driven for the current key —
// never published as the wrong shader.
TEST_F(MaterialPipelineCompilationTest, AsyncPublish_StaleKeyDiscardedAndRedriven)
{
    MaterialDocument doc{};
    doc.materialName = "StaleKey";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());

    // Reproduce the in-flight window: force the material back to "no pipeline yet"
    // so the drain reaches the key comparison (the valid-pipeline guard would
    // otherwise short-circuit before it).
    Material::TestFactory::SetGraphicsPipelineId(*mat, {});
    ASSERT_FALSE(mat->GetGraphicsPipelineId().IsValid());

    // Enqueue a STALE publish: a bogus-but-valid pid compiled against a DIFFERENT
    // surface, as if the document changed after this compile started. The live key
    // still resolves to standard_pbr, so the keys mismatch.
    ShaderCacheKey staleKey{};
    staleKey.VariantKey = mat->GetVariantKey();
    // != live standard_pbr
    staleKey.Source = MakeShaderSourceKey("Surfaces/unlit_solid.glsl", "", mat->GetMaterialAssetPath());
    const Rendering::GraphicsPipelineId bogus{777777u};
    m_rs->Materials().EnqueueBasePipelinePublishForTesting(guid, bogus, nullptr, staleKey);

    m_rs->Materials().FlushAsyncMaterialCompiles();

    // The stale pid must be discarded; the re-drive (synchronous fallback headless)
    // compiled the material's live surface into a real, different pipeline.
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid())
        << "re-drive must compile the live key into a valid pipeline";
    EXPECT_NE(mat->GetGraphicsPipelineId().Value, bogus.Value)
        << "the stale-key pipeline must be discarded, not published";
    EXPECT_NE(mat->GetShaderMeta(), nullptr);
}

// The failed-publish restore must not CLOBBER either: when a synchronous
// (re)compile published a fresh pipeline while the failed async compile was in
// flight, its stale last-good stash must not overwrite the newer valid id —
// the restore applies only while the material still has no pipeline.
TEST_F(MaterialPipelineCompilationTest, AsyncPublish_FailedCompileDoesNotClobberValidPipeline)
{
    MaterialDocument doc{};
    doc.materialName = "FailedNoClobber";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc); // sync => valid pid
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const auto freshPid = mat->GetGraphicsPipelineId();

    ShaderCacheKey liveKey{};
    liveKey.VariantKey = mat->GetVariantKey();
    liveKey.Source = MakeShaderSourceKey(mat->GetCompileSpec().surfaceShaderPath, mat->GetCompileSpec().vertexModifierPath,
                                         mat->GetMaterialAssetPath());
    // A failed publish (invalid result id) carrying a STALE last-good — an id
    // retired by an older submit, superseded by the pipeline published above.
    const Rendering::GraphicsPipelineId staleLastGood{freshPid.Value + 100000u};
    m_rs->Materials().EnqueueBasePipelinePublishForTesting(
        guid, Rendering::GraphicsPipelineId{}, nullptr, liveKey, staleLastGood);

    m_rs->Materials().FlushAsyncMaterialCompiles();

    EXPECT_EQ(mat->GetGraphicsPipelineId().Value, freshPid.Value)
        << "a failed publish's stale last-good must not clobber a pipeline "
           "something newer already published";
}

namespace
{
// A throwaway project root holding one declared surface, "declared.glsl",
// installed as the material build context's project root so a document naming
// it resolves there. Removed with the object.
struct DeclaredSurfaceProject
{
    DeclaredSurfaceProject(MaterialSystem& materials, const std::filesystem::path& shaderDir)
        : Root(std::filesystem::temp_directory_path() /
               ("ge_declared_publish_" +
                std::to_string(::testing::UnitTest::GetInstance()->random_seed())))
    {
        std::filesystem::create_directories(Root);
        MaterialBuildContext ctx{};
        ctx.AdapterShaderDir = shaderDir;
        ctx.CacheRoot = std::filesystem::temp_directory_path() / "ge_test_shader_cache";
        ctx.IncludeDirs = {shaderDir};
        ctx.ProjectRoots = {Root};
        materials.SetMaterialBuildContext(ctx);
    }
    ~DeclaredSurfaceProject()
    {
        std::error_code ec;
        std::filesystem::remove_all(Root, ec);
    }
    // Writes the surface and announces the edit, as the file watcher does.
    void WriteSurface(const char* declarations) const
    {
        std::ofstream out(Root / "declared.glsl", std::ios::binary | std::ios::trunc);
        out << declarations
            << "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
               "    SurfaceOutput o = DefaultSurfaceOutput();\n"
               "    return o;\n"
               "}\n";
        out.close();
        Rendering::NotifyShaderSourcesChanged();
    }
    std::filesystem::path Root;
};

ShaderCacheKey LiveKeyOf(const Material& mat)
{
    ShaderCacheKey key{};
    key.VariantKey = mat.GetVariantKey();
    key.Source = MakeShaderSourceKey(mat.GetCompileSpec().surfaceShaderPath, mat.GetCompileSpec().vertexModifierPath,
                                     mat.GetMaterialAssetPath());
    return key;
}
} // namespace

// The declared-property table is bound WITH the pipeline: a successful async
// publish re-lays the CPU cache from the program it compiled, so a `// @property`
// edit that adds, removes or reorders lanes reaches the CPU side in the frame the
// new shader binds — never at submit, while the old shader still renders.
TEST_F(MaterialPipelineCompilationTest, AsyncPublish_SuccessAppliesTheDeclaredTable)
{
    DeclaredSurfaceProject project(m_rs->Materials(), m_shaderDir);
    project.WriteSurface("// @property float density default=1\n");

    MaterialDocument doc{};
    doc.materialName = "DeclaredPublish";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "declared.glsl";
    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc); // sync => valid pid
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    ASSERT_NE(mat->GetDeclaredProperties(), nullptr);
    ASSERT_NE(mat->GetDeclaredProperties()->Find("density"), nullptr);
    ASSERT_EQ(mat->GetDeclaredProperties()->Find("extra"), nullptr);

    // The edit adds a lane; the submit retired the pipeline while the worker
    // compiles it.
    project.WriteSurface("// @property float density default=1\n"
                         "// @property float extra default=2\n");
    Material::TestFactory::SetGraphicsPipelineId(*mat, {});

    const Rendering::GraphicsPipelineId published{555555u};
    m_rs->Materials().EnqueueBasePipelinePublishForTesting(guid, published, nullptr, LiveKeyOf(*mat));
    m_rs->Materials().FlushAsyncMaterialCompiles();

    ASSERT_EQ(mat->GetGraphicsPipelineId().Value, published.Value) << "the publish must have landed";
    ASSERT_NE(mat->GetDeclaredProperties(), nullptr);
    EXPECT_NE(mat->GetDeclaredProperties()->Find("extra"), nullptr)
        << "a successful publish must re-lay the declared table from the program it compiled";
}

// A FAILED publish restores the last-good pipeline and leaves its declared table
// alone: re-laying the lanes for a shader that never bound would put the CPU
// cache out of step with the shader still rendering.
TEST_F(MaterialPipelineCompilationTest, AsyncPublish_FailedCompileKeepsTheDeclaredTable)
{
    DeclaredSurfaceProject project(m_rs->Materials(), m_shaderDir);
    project.WriteSurface("// @property float density default=1\n");

    MaterialDocument doc{};
    doc.materialName = "DeclaredPublishFailed";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "declared.glsl";
    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc); // sync => valid pid
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const auto lastGood = mat->GetGraphicsPipelineId();
    const ShaderPropertyTable* table = mat->GetDeclaredProperties();
    ASSERT_NE(table, nullptr);
    ASSERT_NE(table->Find("density"), nullptr);

    // The edit adds a lane but the compile FAILS: an invalid result id carrying
    // the retired id as last-good.
    project.WriteSurface("// @property float density default=1\n"
                         "// @property float extra default=2\n");
    Material::TestFactory::SetGraphicsPipelineId(*mat, {});

    m_rs->Materials().EnqueueBasePipelinePublishForTesting(
        guid, Rendering::GraphicsPipelineId{}, nullptr, LiveKeyOf(*mat), lastGood);
    m_rs->Materials().FlushAsyncMaterialCompiles();

    EXPECT_EQ(mat->GetGraphicsPipelineId().Value, lastGood.Value)
        << "a failed publish must restore the last-good pipeline";
    EXPECT_EQ(mat->GetDeclaredProperties(), table)
        << "a failed publish must leave the last-good shader's declared table in place";
    ASSERT_NE(mat->GetDeclaredProperties(), nullptr);
    EXPECT_EQ(mat->GetDeclaredProperties()->Find("extra"), nullptr)
        << "the lane the failed program declared must not appear on the CPU side";
}

// Registration takes a surface's texture slots from the shader source cache: a rewrite that no
// announcement reports keeps the held slots, and an announced edit resolves the new ones.
TEST_F(MaterialPipelineCompilationTest, SurfaceTextureSlotsComeFromTheHeldSurfaceUntilAnEditIsAnnounced)
{
    MaterialSystem& materials = m_rs->Materials();
    const DeclaredSurfaceProject project(materials, m_shaderDir);
    project.WriteSurface("// @texture flowMask linear\n");
    MaterialDocument doc{};
    doc.materialName = "HeldSurfaceSlots";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "declared.glsl";
    const std::vector<std::string> held{"flowMask"};
    EXPECT_EQ(materials.ResolveSurfaceTextureUse(doc, {}).DeclaredNames, held);

    std::ofstream(project.Root / "declared.glsl", std::ios::binary | std::ios::trunc) << "// @texture auxMask linear\n";
    EXPECT_EQ(materials.ResolveSurfaceTextureUse(doc, {}).DeclaredNames, held)
        << "the surface was read again although no edit was announced";

    project.WriteSurface("// @texture auxMask linear\n");
    EXPECT_EQ(materials.ResolveSurfaceTextureUse(doc, {}).DeclaredNames, std::vector<std::string>{"auxMask"})
        << "an announced edit kept the old slots";
}

// The tangent need of a graph surface beside its material comes from the shader source cache: a
// rewrite that no announcement reports keeps it, and an announced edit is read. A surface the chain
// finds under another root is not the material's own graph surface.
TEST_F(MaterialPipelineCompilationTest, TheTangentNeedOfAGraphSurfaceComesFromTheHeldSurfaceUntilAnEditIsAnnounced)
{
    constexpr const char* kTangentGraph = "// @sg-graph     Held\n// @sg-stage     surface\n// @sg-variant   HAS_TANGENT\n";
    constexpr const char* kPlainGraph = "// @sg-graph     Held\n// @sg-stage     surface\n";
    const DeclaredSurfaceProject project(m_rs->Materials(), m_shaderDir);
    project.WriteSurface(kTangentGraph);
    MaterialDocument doc{};
    doc.surfaceShader = "declared.glsl";
    const std::filesystem::path materialPath = project.Root / "graph.material";
    const std::filesystem::path surfacePath = std::filesystem::absolute(project.Root / "declared.glsl");
    EXPECT_EQ(InferVertexAttributeFlagsFromDocument(doc, materialPath, surfacePath),
              VertexAttributeFlags::StandardMeshWithTangent);

    std::ofstream(project.Root / "declared.glsl", std::ios::binary | std::ios::trunc) << kPlainGraph;
    EXPECT_EQ(InferVertexAttributeFlagsFromDocument(doc, materialPath, surfacePath),
              VertexAttributeFlags::StandardMeshWithTangent)
        << "the surface was read again although no edit was announced";

    project.WriteSurface(kPlainGraph);
    EXPECT_EQ(InferVertexAttributeFlagsFromDocument(doc, materialPath, surfacePath), VertexAttributeFlags::StandardMesh)
        << "an announced edit kept the old tangent need";

    project.WriteSurface(kTangentGraph);
    EXPECT_EQ(InferVertexAttributeFlagsFromDocument(doc, project.Root / "Other" / "graph.material", surfacePath),
              VertexAttributeFlags::StandardMesh)
        << "a surface found under another root counted as the material's own graph surface";
}

// T6, both halves against one material through the production paths: a
// recompile of an unchanged document moves the compile version and leaves the
// content revision alone; a parameter edit through the ordinary setter moves
// the content revision and leaves the compile version alone. The two counters
// answer different questions and a consumer must read the right one.
TEST_F(MaterialPipelineCompilationTest, RecompileMovesVersionOnlyAndParameterEditMovesRevisionOnly)
{
    MaterialDocument doc{};
    doc.materialName = "TwoCounters";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());

    const uint32_t versionBeforeRecompile = mat->GetVersion();
    const uint32_t revisionBeforeRecompile = mat->GetContentRevision();
    m_rs->Materials().RecompileMaterialPipeline(guid, doc);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid())
        << "the headless inline fallback must republish before the call returns";
    EXPECT_GT(mat->GetVersion(), versionBeforeRecompile)
        << "a recompile must bump the version so stale variant-cache rows retire";
    EXPECT_EQ(mat->GetContentRevision(), revisionBeforeRecompile)
        << "recompiling an unchanged document is not a content change";

    const uint32_t versionBeforeEdit = mat->GetVersion();
    const uint32_t revisionBeforeEdit = mat->GetContentRevision();
    mat->SetFloat("roughness"_sid, 0.125f);
    EXPECT_GT(mat->GetContentRevision(), revisionBeforeEdit);
    EXPECT_EQ(mat->GetVersion(), versionBeforeEdit)
        << "a parameter edit must not read as a recompile";
}

// User keywords: an in-place .material hot-reload that flips the keyword set must
// recompile the pipeline (route through CompileMaterialPipeline), while a no-op
// re-register must not.
TEST_F(MaterialPipelineCompilationTest, KeywordEditRecompilesPipeline)
{
    const GUID guid = GUID::Generate();
    MaterialDocument doc{};
    doc.materialName = "KwMat";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.keywords = {"FLOW_MODE"};

    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());

    const uint32_t versionA = mat->GetVersion();
    EXPECT_NE(mat->GetVariantKey().userKeywordHash, 0ull);

    // Hot-reload: same GUID, different keyword set -> variant key changes ->
    // pipelineAffectingChanged -> recompile (version bumps).
    doc.keywords = {"HIGH_DETAIL"};
    Material* mat2 = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    EXPECT_EQ(mat2, mat); // in-place reload keeps the Material*
    EXPECT_GT(mat->GetVersion(), versionA) << "keyword flip must recompile";

    // No-op re-register with the SAME keyword set -> no pipeline-affecting change.
    const uint32_t versionB = mat->GetVersion();
    m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    EXPECT_EQ(mat->GetVersion(), versionB) << "identical keywords must not recompile";
}

// An async recompile requested while a base compile is already in flight
// supersedes it: the in-flight result must be discarded at publish and re-driven
// against the current sources. The cache key is identical in this window (a
// content edit does not move it), so the F1 key guard cannot catch it — without
// the redrive mark the pre-edit result publishes as if current.
TEST_F(MaterialPipelineCompilationTest, RecompileAsync_SupersededInFlightResultRedriven)
{
    MaterialDocument doc{};
    doc.materialName = "SupersededRecompile";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());

    // Simulate the in-flight window: the seam marks the GUID in flight and queues
    // a result carrying the material's LIVE key (as a real worker would after a
    // content-only edit) with a bogus-but-valid pipeline id standing in for the
    // pre-edit compile.
    ShaderCacheKey liveKey{};
    liveKey.VariantKey = mat->GetVariantKey();
    liveKey.Source = MakeShaderSourceKey(mat->GetCompileSpec().surfaceShaderPath, mat->GetCompileSpec().vertexModifierPath,
                                         mat->GetMaterialAssetPath());
    const Rendering::GraphicsPipelineId bogus{888888u};
    m_rs->Materials().EnqueueBasePipelinePublishForTesting(guid, bogus, nullptr, liveKey);

    // The supersede: a recompile lands while that compile is "in flight". It
    // retires the pipeline and coalesces into a redrive mark instead of a
    // duplicate submit.
    m_rs->Materials().RecompileMaterialPipeline(guid, doc);
    ASSERT_FALSE(mat->GetGraphicsPipelineId().IsValid());

    m_rs->Materials().FlushAsyncMaterialCompiles();

    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid())
        << "the re-drive must compile the live sources into a valid pipeline";
    EXPECT_NE(mat->GetGraphicsPipelineId().Value, bogus.Value)
        << "the superseded in-flight result must be discarded, never published";
}

// RecompileMaterialPipeline must refresh the material's user texture-slot map
// in lockstep with the recompose: a surface edit can repack
// the GE_TEXSLOT_* ordinals, and a recompiled shader reading new ordinals
// against a stale routing map silently binds textures to the wrong physical
// slots. Also exercises project-root surface resolution end-to-end: the
// material has no asset path (headless registration), so both the slot
// resolution and the shaderc compile resolve the surface purely through
// MaterialBuildContext::ProjectRoots.
TEST_F(MaterialPipelineCompilationTest, RecompileRefreshesUserTextureSlotMap)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_recompile_slotmap_" +
         std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot);

    // v1: flowMask is the only user name -> packs to ordinal 2.
    {
        std::ofstream out(projectRoot / "slots_v1.glsl", std::ios::binary);
        out << "// @texture albedoMap srgb\n"
               "// @texture normalMap linear\n"
               "// @texture flowMask linear\n"
               "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
               "    SurfaceOutput o = DefaultSurfaceOutput();\n"
               "    o.baseColor = texture(GE_USER_TEXTURE(flowMask), sIn.uv0).rgb;\n"
               "    return o;\n"
               "}\n";
    }
    // v2: auxMask sorts before flowMask -> auxMask=2, flowMask=3.
    {
        std::ofstream out(projectRoot / "slots_v2.glsl", std::ios::binary);
        out << "// @texture albedoMap srgb\n"
               "// @texture normalMap linear\n"
               "// @texture auxMask linear\n"
               "// @texture flowMask linear\n"
               "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
               "    SurfaceOutput o = DefaultSurfaceOutput();\n"
               "    o.baseColor = texture(GE_USER_TEXTURE(flowMask), sIn.uv0).rgb\n"
               "                * texture(GE_USER_TEXTURE(auxMask), sIn.uv0).rgb;\n"
               "    return o;\n"
               "}\n";
    }

    // Re-inject the build context with the temp dir as the LIVE project root.
    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = std::filesystem::temp_directory_path() / "ge_test_shader_cache";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    MaterialDocument doc{};
    doc.materialName = "RecompileSlotMap";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "slots_v1.glsl";

    GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid())
        << "project-root-resolved surface must compile without a material asset path";

    // v1 routing: flowMask -> ordinal 2 (kMetalRough's physical slot).
    mat->SetBindlessTextureIndex("flowMask"_sid, 77u);
    EXPECT_EQ(mat->GetBindlessTextureIndex(TextureSlot::kMetalRough), 77u);

    // Recompose against v2: the packed ordinals move (auxMask=2, flowMask=3).
    MaterialDocument doc2 = doc;
    doc2.surfaceShader = "slots_v2.glsl";
    m_rs->Materials().RecompileMaterialPipeline(guid, doc2);

    mat->SetBindlessTextureIndex("flowMask"_sid, 88u);
    EXPECT_EQ(mat->GetBindlessTextureIndex(TextureSlot::kEmissive), 88u)
        << "recompile must refresh the name->slot routing map in lockstep with the recompose";
    mat->SetBindlessTextureIndex("auxMask"_sid, 99u);
    EXPECT_EQ(mat->GetBindlessTextureIndex(TextureSlot::kMetalRough), 99u);

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// ---- Parallax: a bound height map on a surface that declares one ----
//
// The Parallax keyword is derived from the document's binding AND the resolved surface's declared
// slots, so it is decided where registration resolves the surface. A refusal states the fix and
// reports once per material: runtime materials re-register every frame.

namespace
{
MaterialDocument MakeHeightMappedDocument(const char* name, const char* surfaceShader)
{
    MaterialDocument doc{};
    doc.materialName = name;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = surfaceShader;
    doc.textures["heightMap"] = "__embedded__:0"; // headless-safe live ref
    return doc;
}

bool CompilesParallax(const Material& mat)
{
    const std::vector<std::string> defines = GenerateDefines(mat.GetVariantKey(), "StandardPBR");
    return std::find(defines.begin(), defines.end(), "GE_PARALLAX_ENABLED") != defines.end();
}

// The runtime compiles at optimization level zero, so the march's function name survives into the
// fragment SPIR-V: its presence is what the GPU runs, where the key is only what was asked for.
bool FragmentMarches(const std::vector<uint8_t>& fragmentBytes)
{
    const std::string name = "GE_ParallaxMarch";
    return std::search(fragmentBytes.begin(), fragmentBytes.end(), name.begin(), name.end()) != fragmentBytes.end();
}

// The fragment SPIR-V of a registered material's base pipeline.
std::vector<uint8_t> BasePipelineFragment(IDevice& device, const Material& mat)
{
    const auto* desc = device.LookupGraphicsPipeline(mat.GetGraphicsPipelineId());
    if (!desc || !desc->PixelShader)
        return {};
    return *desc->PixelShader;
}

constexpr MaterialKeyword kWorldColourPass =
    MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | MaterialKeyword::IBL | MaterialKeyword::Instanced;

// A draw-time colour variant compile, keyed the way PipelineVariantCache keys one: the material's
// variant key with the pass keywords and the mesh's vertex flags, and the material's sources.
std::shared_ptr<SharedShaderVariant> CompileColourVariant(ShaderCompilationCache& cache, const Material& mat,
                                                          const MaterialBuildContext& buildContext)
{
    ShaderCacheKey key{};
    key.VariantKey = mat.GetVariantKey();
    key.VariantKey.materialKeywords |= kWorldColourPass;
    key.VariantKey.vertexFlags = VertexAttributeFlags::StandardMeshWithTangent;
    key.Source = MakeShaderSourceKey(mat.GetCompileSpec().surfaceShaderPath, mat.GetCompileSpec().vertexModifierPath,
                                     mat.GetMaterialAssetPath());
    return cache.GetOrCompile(key, mat.GetCompileSpec(), buildContext, mat.GetName(), mat.GetMaterialAssetPath(),
                              ShaderSourceKind::SpirV);
}

constexpr std::string_view kTriplanarRefusal =
    "Surfaces/triplanar_pbr does not use a Height map; bind it on a Standard PBR material";
constexpr std::string_view kHexTilingRefusal =
    "Parallax cannot combine with hex tiling: turn Hex Tiling off, or remove the Height map";
} // namespace

TEST_F(MaterialPipelineCompilationTest, HeightMapOnTheStandardSurfaceCompilesTheParallaxVariant)
{
    MaterialDocument doc = MakeHeightMappedDocument("Relief", "Surfaces/standard_pbr.glsl");
    doc.textureTransforms["heightMap"] = {3.0f, 0.0f, 0.25f, 0.0f, 0.0f, 3.0f, 0.5f, 0.0f};

    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_TRUE(CompilesParallax(*mat));
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid()) << "the parallax variant must compile";
    EXPECT_TRUE(FragmentMarches(BasePipelineFragment(*m_device, *mat)))
        << "the registered key carries Parallax, so the compiled base pipeline must march";

    // heightMap is the surface's own name on ordinal 6, and its tiling lands there with it.
    mat->SetBindlessTextureIndex("heightMap"_sid, 57u);
    EXPECT_EQ(mat->GetBindlessTextureIndex(static_cast<TextureSlot>(6)), 57u);
    const float* heightRows = mat->GetTextureTransforms() + 6 * 8;
    EXPECT_EQ(heightRows[0], 3.0f);
    EXPECT_EQ(heightRows[2], 0.25f);
    EXPECT_EQ(heightRows[5], 3.0f);
    EXPECT_EQ(heightRows[6], 0.5f);

    // Binding the map is the whole opt-in: the relief depth defaults to 0.02 of a repeat.
    EXPECT_FLOAT_EQ(mat->GetFloat("reliefDepth"_sid, -1.0f), 0.02f);

    MaterialDocument unbound = doc;
    unbound.textures["heightMap"] = "";
    Material* flat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), unbound);
    ASSERT_NE(flat, nullptr);
    EXPECT_FALSE(CompilesParallax(*flat)) << "an empty height slot compiles no march";
    EXPECT_FALSE(FragmentMarches(BasePipelineFragment(*m_device, *flat)));
}

// Every live compile after registration goes through ShaderCompilationCache, which rebuilds the
// document from the material's compile spec: the base pipeline, its asynchronous recompile, the
// prewarm and the draw-time pass variants. None of them sees the material's texture bindings, so
// the registered decision has to reach the compiled program through the spec.
TEST_F(MaterialPipelineCompilationTest, CacheDrivenCompilesOfAParallaxMaterialMarch)
{
    const MaterialDocument doc = MakeHeightMappedDocument("CacheRelief", "Surfaces/standard_pbr.glsl");
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(CompilesParallax(*mat)) << "the premise: registration derived the keyword";

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = std::filesystem::temp_directory_path() / ("ge_cache_parallax_" + GUID::Generate().ToString());
    ctx.IncludeDirs = {m_shaderDir};
    ShaderCompilationCache cache;

    // The shape of the base compile and the prewarm: the material's key and its spec.
    ShaderCacheKey key{};
    key.VariantKey = mat->GetVariantKey();
    key.VariantKey.materialKeywords |= kWorldColourPass;
    key.VariantKey.vertexFlags = VertexAttributeFlags::StandardMeshWithTangent;
    key.Source.SurfaceShaderPath = mat->GetCompileSpec().surfaceShaderPath;
    const auto compiled = cache.GetOrCompile(key, mat->GetCompileSpec(), ctx, "CacheRelief", {}, ShaderSourceKind::SpirV);
    ASSERT_TRUE(compiled) << "compile failed";
    EXPECT_TRUE(FragmentMarches(compiled->fragmentBytes)) << "GetOrCompile compiled the flat program";

    // The shape of the draw-time colour variant.
    const auto variant = CompileColourVariant(cache, *mat, ctx);
    ASSERT_TRUE(variant) << "compile failed";
    EXPECT_TRUE(FragmentMarches(variant->fragmentBytes)) << "the colour variant compiled the flat program";

    // A refused material (hex tiling on) keeps the flat program on the same paths.
    MaterialDocument hex = doc;
    hex.materialName = "CacheHexRelief";
    hex.properties["hexTiling"] = 1.0f;
    Material* refused = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), hex);
    ASSERT_NE(refused, nullptr);
    const auto refusedVariant = CompileColourVariant(cache, *refused, ctx);
    ASSERT_TRUE(refusedVariant) << "compile failed";
    EXPECT_FALSE(FragmentMarches(refusedVariant->fragmentBytes));

    std::error_code ec;
    std::filesystem::remove_all(ctx.CacheRoot, ec);
}

TEST_F(MaterialPipelineCompilationTest, HeightMapOnTriplanarIsRefusedNamingTheSurface)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    Logger::Log::Warning("parallax refusal capture live");

    const GUID guid = GUID::Generate();
    const MaterialDocument doc = MakeHeightMappedDocument("TriplanarRelief", "Surfaces/triplanar_pbr.glsl");
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_FALSE(CompilesParallax(*mat));
    m_rs->Materials().RegisterMaterialFromDocument(guid, doc);

    Logger::Log::Flush();
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "parallax refusal capture live"), 1u) << "capture not live";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, kTriplanarRefusal), 1u)
        << "the refusal names the surface, states the fix, and reports once";
    EXPECT_NE(TestLog::FirstLineContaining(lines, kTriplanarRefusal).find("TriplanarRelief"), std::string::npos)
        << "the report names the material";
}

TEST_F(MaterialPipelineCompilationTest, HexTilingWithAHeightMapIsRefused)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    Logger::Log::Warning("hex refusal capture live");

    MaterialDocument doc = MakeHeightMappedDocument("HexRelief", "Surfaces/standard_pbr.glsl");
    doc.properties["hexTiling"] = 1.0f;
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_FALSE(CompilesParallax(*mat)) << "the material renders without parallax";

    Logger::Log::Flush();
    ASSERT_EQ(TestLog::CountLinesContaining(lines, "hex refusal capture live"), 1u) << "capture not live";
    EXPECT_EQ(TestLog::CountLinesContaining(lines, kHexTilingRefusal), 1u);
}

// The material inspector lays out a document no open scene uses, and a document just edited, the
// way registration will build it: the refusal comes from the document itself, with no material
// registered.
TEST_F(MaterialPipelineCompilationTest, AnUnregisteredDocumentShowsItsRefusal)
{
    MaterialDocument doc = MakeHeightMappedDocument("RefusalRow", "Surfaces/standard_pbr.glsl");
    doc.properties["hexTiling"] = 1.0f;
    const auto hex = m_rs->Materials().ResolveSurfaceTextureUse(doc, {});
    EXPECT_EQ(hex.ParallaxRefusal, kHexTilingRefusal);
    EXPECT_NE(std::find(hex.DeclaredNames.begin(), hex.DeclaredNames.end(), "heightMap"), hex.DeclaredNames.end())
        << "the standard surface's declared names lost its height map";

    doc.properties["hexTiling"] = 0.0f;
    const auto fixed = m_rs->Materials().ResolveSurfaceTextureUse(doc, {});
    EXPECT_TRUE(fixed.ParallaxRefusal.empty()) << fixed.ParallaxRefusal;

    const MaterialDocument triplanar = MakeHeightMappedDocument("RefusalRow", "Surfaces/triplanar_pbr.glsl");
    EXPECT_EQ(m_rs->Materials().ResolveSurfaceTextureUse(triplanar, {}).ParallaxRefusal, kTriplanarRefusal);

    // Registration decides by the same rule: the refused document compiles no march, the fixed one does.
    doc.properties["hexTiling"] = 1.0f;
    Material* refused = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(refused, nullptr);
    EXPECT_FALSE(CompilesParallax(*refused));
    doc.properties["hexTiling"] = 0.0f;
    Material* marching = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(marching, nullptr);
    EXPECT_TRUE(CompilesParallax(*marching));
}

// A refusal names a surface in a folder named "Café" by that folder. The code page spells this name,
// but the surface's name is UTF-8 text. This test is red only on a machine whose code page is not
// UTF-8.
TEST_F(MaterialPipelineCompilationTest, ARefusalNamesASurfaceInAFolderTheCodePageSpells)
{
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() / ("ge_refusal_cafe_" + GUID::Generate().ToString());
    const std::filesystem::path surface = root / PathFromUtf8("Caf\xC3\xA9") / "triplanar_pbr.glsl";
    std::filesystem::create_directories(surface.parent_path());
    std::filesystem::copy_file(m_shaderDir / "Surfaces" / "triplanar_pbr.glsl", surface);

    const MaterialDocument doc = MakeHeightMappedDocument("RefusalRow", "Caf\xC3\xA9/triplanar_pbr.glsl");
    EXPECT_EQ(m_rs->Materials().ResolveSurfaceTextureUse(doc, root / "relief.material").ParallaxRefusal,
              "Caf\xC3\xA9/triplanar_pbr does not use a Height map; bind it on a Standard PBR material");
    std::error_code error;
    std::filesystem::remove_all(root, error);
}

// A surface .glsl edit must reach the registered materials that use it:
// NotifyShaderSourceEdited + the BeginFrame drain invalidate the in-memory
// shader cache entries for that file and recompile the referencing pipelines.
TEST_F(MaterialPipelineCompilationTest, ShaderSourceEditPropagatesToRegisteredMaterials)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_shader_edit_prop_" +
         std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot);

    // No mtime handling: the disk shaderpkg key hashes the CONTENT of the surface
    // the composer substitutes as a literal #include, so a same-tick rewrite keys
    // differently and the pipeline-id assertions below cannot see a stale package.
    WriteSurface(projectRoot / "edit_me.glsl", "vec3(0.0, 1.0, 0.0)");
    WriteSurface(projectRoot / "bystander.glsl", "vec3(0.5, 0.5, 0.5)");

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = std::filesystem::temp_directory_path() / "ge_test_shader_cache";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    MaterialDocument docA{};
    docA.materialName = "EditTarget";
    docA.lightingModel = "StandardPBR";
    docA.surfaceShader = "edit_me.glsl";
    MaterialDocument docB = docA;
    docB.materialName = "Bystander";
    docB.surfaceShader = "bystander.glsl";

    const GUID guidA = GUID::Generate();
    const GUID guidB = GUID::Generate();
    Material* matA = m_rs->Materials().RegisterMaterialFromDocument(guidA, docA);
    Material* matB = m_rs->Materials().RegisterMaterialFromDocument(guidB, docB);
    ASSERT_NE(matA, nullptr);
    ASSERT_NE(matB, nullptr);
    ASSERT_TRUE(matA->GetGraphicsPipelineId().IsValid());
    ASSERT_TRUE(matB->GetGraphicsPipelineId().IsValid());
    const auto idA1 = matA->GetGraphicsPipelineId();
    const auto idB1 = matB->GetGraphicsPipelineId();

    // Valid edit: new SPIR-V -> new interned pipeline id for A; B untouched.
    WriteSurface(projectRoot / "edit_me.glsl", "vec3(1.0, 0.0, 0.0)");
    m_rs->Materials().NotifyShaderSourceEdited(projectRoot / "edit_me.glsl");
    m_rs->Materials().DrainPendingShaderSourceEdits();
    ASSERT_TRUE(matA->GetGraphicsPipelineId().IsValid());
    EXPECT_NE(matA->GetGraphicsPipelineId().Value, idA1.Value)
        << "a surface content edit must produce a recompiled pipeline";
    EXPECT_EQ(matB->GetGraphicsPipelineId().Value, idB1.Value)
        << "materials on other surfaces must not be touched";
    const auto idA2 = matA->GetGraphicsPipelineId();

    // Broken edit: compile fails, the previous pipeline must survive
    // (fail-visible: mesh keeps rendering with the last good shader).
    WriteSurface(projectRoot / "edit_me.glsl", "vec3(1.0, 0.0, 0.0"); // unbalanced paren
    m_rs->Materials().NotifyShaderSourceEdited(projectRoot / "edit_me.glsl");
    m_rs->Materials().DrainPendingShaderSourceEdits();
    ASSERT_TRUE(matA->GetGraphicsPipelineId().IsValid());
    EXPECT_EQ(matA->GetGraphicsPipelineId().Value, idA2.Value)
        << "a failed recompile must keep the previous pipeline running";

    // Fix it: the failure memo must not wedge the material — the next edit
    // recompiles and publishes a fresh pipeline.
    WriteSurface(projectRoot / "edit_me.glsl", "vec3(0.0, 0.0, 1.0)");
    m_rs->Materials().NotifyShaderSourceEdited(projectRoot / "edit_me.glsl");
    m_rs->Materials().DrainPendingShaderSourceEdits();
    ASSERT_TRUE(matA->GetGraphicsPipelineId().IsValid());
    EXPECT_NE(matA->GetGraphicsPipelineId().Value, idA2.Value)
        << "a fixed surface must recompile after a failed edit";

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// The edit of an include whose file name has letters outside the code page recompiles the materials that read it.
TEST_F(MaterialPipelineCompilationTest, AnIncludeEditOutsideTheCodePageRecompilesItsMaterials)
{
    namespace fs = std::filesystem;
    const TestUtils::ScopedTempDir project(TestUtils::MakeUniqueTempDirectory("ge_include_edit_text"));
    // Greek and Hebrew letters: no code page holds both.
    const std::string includeName = "Tint_\xCE\xA9\xD7\x90.glsl";
    const fs::path include = project.Path() / PathFromUtf8(includeName);
    WriteProbeInclude(include, "IncludeEditTint", "0.25");
    std::ofstream(project.Path() / "includes_tint.glsl", std::ios::binary)
        << "#include \"" << includeName << "\"\n"
        << "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
           "    SurfaceOutput o = DefaultSurfaceOutput();\n"
           "    o.baseColor = vec3(IncludeEditTint());\n"
           "    return o;\n"
           "}\n";

    MaterialBuildContext context{};
    context.AdapterShaderDir = m_shaderDir;
    context.CacheRoot = project.Path() / ".Cache" / "Shaders";
    context.IncludeDirs = {m_shaderDir};
    context.ProjectRoots = {project.Path()};
    m_rs->Materials().SetMaterialBuildContext(context);
    Material* material = RegisterOn("IncludeEditTarget", "includes_tint.glsl");
    ASSERT_NE(material, nullptr);
    const auto before = material->GetGraphicsPipelineId();

    WriteProbeInclude(include, "IncludeEditTint", "0.75");
    m_rs->Materials().NotifyShaderSourceEdited(include);
    m_rs->Materials().DrainPendingShaderSourceEdits();
    ASSERT_TRUE(material->GetGraphicsPipelineId().IsValid());
    EXPECT_NE(material->GetGraphicsPipelineId().Value, before.Value) << "the include edit did not recompile";
}

// The compile path holds every shader source it has read and reads one again
// only after an announcement. In the editor that announcement is the file
// watcher's shader event, which reaches the source cache through
// MaterialSystem's shader-source lane on the watcher thread itself, so a build
// that runs before the next frame's drain already reads the edited bytes.
TEST_F(MaterialPipelineCompilationTest, AWatcherEventForAnEditedIncludeMakesTheNextBuildReadIt)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
                          ("ge_watched_include_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path include = root / "watched_probe.glsl";
    const ShaderProgramCompileRequest request =
        ProbeProgramRequest(root, "watched_include", "watched_probe.glsl", "GE_WatchedProbe");

    WriteProbeInclude(include, "GE_WatchedProbe", "1.0");
    const ShaderProgramCompileResult before = CompileProgram(request);
    ASSERT_FALSE(before.stageBytes.empty());

    // Edited on disk, nothing reported yet: the held bytes still key and
    // compile the program, so no file is read per build.
    WriteProbeInclude(include, "GE_WatchedProbe", "2.0");
    const ShaderProgramCompileResult unreported = CompileProgram(request);
    EXPECT_EQ(unreported.outputDir, before.outputDir) << "an unreported edit was read from disk";

    // The watcher's report of the edit, delivered the way AssetManager delivers
    // it: a Shader-typed content event on the dispatcher MaterialSystem
    // subscribed to. The next build folds and compiles the new bytes.
    AssetEventDispatcher dispatcher;
    m_rs->Materials().InstallReloadInvalidator(dispatcher);
    dispatcher.DispatchEvent(
        AssetEvent(AssetEventType::AssetModified, GUID::Generate(), AssetType::Shader, include));
    const ShaderProgramCompileResult reported = CompileProgram(request);
    EXPECT_NE(reported.outputDir, before.outputDir) << "the watcher's event did not make the build read the edit";
    EXPECT_NE(reported.stageBytes.at("fs"), before.stageBytes.at("fs"))
        << "the program compiled from the bytes held before the edit";

    // The subscription refers to this dispatcher: detach before it goes.
    m_rs->Shutdown();
    m_rs.reset();
    std::error_code ec;
    fs::remove_all(root, ec);
}

// A Slang module is a shader source too: the Slang lane checks the modules a
// program imports against the held bytes, so an edit to one must be announced.
// The event carries the type the asset manager classifies from the extension.
TEST_F(MaterialPipelineCompilationTest, AWatcherEventForAnEditedSlangModuleIsAnnounced)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
                          ("ge_watched_slang_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path include = root / "slang_probe.glsl";
    const ShaderProgramCompileRequest request =
        ProbeProgramRequest(root, "watched_slang", "slang_probe.glsl", "GE_SlangProbe");
    WriteProbeInclude(include, "GE_SlangProbe", "1.0");
    const ShaderProgramCompileResult before = CompileProgram(request);
    ASSERT_FALSE(before.stageBytes.empty());

    // The held bytes go stale on disk; only an announcement makes a build read them.
    WriteProbeInclude(include, "GE_SlangProbe", "2.0");
    const fs::path module = root / "lighting.slang";
    AssetEventDispatcher dispatcher;
    m_rs->Materials().InstallReloadInvalidator(dispatcher);
    dispatcher.DispatchEvent(AssetEvent(AssetEventType::AssetModified, GUID::Generate(),
                                        GetAssetTypeFromExtension(module.extension().string()), module));
    const ShaderProgramCompileResult reported = CompileProgram(request);
    EXPECT_NE(reported.outputDir, before.outputDir) << "the edit to a .slang module was not announced";

    // The subscription refers to this dispatcher: detach before it goes.
    m_rs->Shutdown();
    m_rs.reset();
    std::error_code ec;
    fs::remove_all(root, ec);
}

// The inspector's Recompile Shader button is the way out of an edit nobody
// reported, and it passes the material's surfaceShader, which is empty for a
// material on the default surface. The edit it recovers can be in any include
// (the default surface, an engine include), so an empty path must still empty
// the source cache.
TEST_F(MaterialPipelineCompilationTest, AnEditNoticeWithNoSurfaceStillMakesTheNextBuildReadAnUnreportedEdit)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() /
                          ("ge_recompile_no_surface_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::remove_all(root);
    fs::create_directories(root);
    const fs::path include = root / "recompile_probe.glsl";
    const ShaderProgramCompileRequest request =
        ProbeProgramRequest(root, "recompile_no_surface", "recompile_probe.glsl", "GE_RecompileProbe");

    WriteProbeInclude(include, "GE_RecompileProbe", "1.0");
    const ShaderProgramCompileResult before = CompileProgram(request);
    ASSERT_FALSE(before.stageBytes.empty());

    WriteProbeInclude(include, "GE_RecompileProbe", "2.0");
    const ShaderProgramCompileResult unreported = CompileProgram(request);
    EXPECT_EQ(unreported.outputDir, before.outputDir) << "an unreported edit was read from disk";

    m_rs->Materials().NotifyShaderSourceEdited({});
    const ShaderProgramCompileResult recompiled = CompileProgram(request);
    EXPECT_NE(recompiled.outputDir, before.outputDir)
        << "a recompile of a material with no surfaceShader did not make the build read the edit";
    EXPECT_NE(recompiled.stageBytes.at("fs"), before.stageBytes.at("fs"))
        << "the program compiled from the bytes held before the edit";

    std::error_code ec;
    fs::remove_all(root, ec);
}

// The same button on a material on the default surface: the edit it recovers can
// be in that surface, so the registered pipelines of the materials composed with
// it recompile, as those of the materials on a named surface do, and the
// viewport shows the edit, not only the inspector. The project's own copy of the
// default surface shadows the engine's, so the test can edit it.
TEST_F(MaterialPipelineCompilationTest, AnEditNoticeWithNoSurfaceRecompilesTheMaterialsOnTheDefaultSurface)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_recompile_default_surface_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::remove_all(projectRoot);
    fs::create_directories(projectRoot / "Surfaces");
    WriteSurface(projectRoot / "Surfaces" / "standard_surface.glsl", "vec3(0.0, 1.0, 0.0)");
    WriteSurface(projectRoot / "named_surface.glsl", "vec3(0.5, 0.5, 0.5)");

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    Material* onDefault = RegisterOn("OnDefaultSurface", "");
    Material* onNamed = RegisterOn("OnNamedSurface", "named_surface.glsl");
    ASSERT_TRUE(onDefault && onNamed);
    const uint32_t idDefault = onDefault->GetGraphicsPipelineId().Value;
    const uint32_t versionNamed = onNamed->GetVersion();

    // An edit to the default surface that nothing reported, then the button.
    WriteSurface(projectRoot / "Surfaces" / "standard_surface.glsl", "vec3(1.0, 0.0, 0.0)");
    m_rs->Materials().NotifyShaderSourceEdited({});
    for (size_t drains = 0; drains < 32 && onDefault->GetGraphicsPipelineId().Value == idDefault; ++drains)
        m_rs->Materials().DrainPendingShaderSourceEdits();
    EXPECT_NE(onDefault->GetGraphicsPipelineId().Value, idDefault)
        << "a recompile of a material with no surfaceShader left its registered pipeline in place";
    EXPECT_EQ(onNamed->GetVersion(), versionNamed) << "a material on another surface must not recompile";

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// Registration is a per-frame path for a runtime material, and the declared-
// property resolve underneath is filesystem work. A re-registration that changes
// neither shader reference nor the material's directory keeps its table even
// when the file on disk moved (the shader did not recompile either, so the two
// stay coherent); the shader-source edit re-applies it through its own path, and
// a reference change re-resolves on the registration itself.
TEST_F(MaterialPipelineCompilationTest, ReregistrationKeepsTheDeclaredTableUntilAReferenceOrSourceChanges)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_declared_rereg_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot);
    auto writeSurface = [&](const char* file, const char* declarations)
    {
        std::ofstream out(projectRoot / file, std::ios::binary);
        out << declarations
            << "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
               "    SurfaceOutput o = DefaultSurfaceOutput();\n"
               "    return o;\n"
               "}\n";
    };
    writeSurface("declared_a.glsl", "// @property float density default=1\n");
    writeSurface("declared_b.glsl", "// @property float glow default=1\n");

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = std::filesystem::temp_directory_path() / "ge_test_shader_cache";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    MaterialDocument doc{};
    doc.materialName = "DeclaredReregistration";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "declared_a.glsl";
    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const ShaderPropertyTable* table = mat->GetDeclaredProperties();
    ASSERT_NE(table, nullptr);
    ASSERT_NE(table->Find("density"), nullptr);

    // An announced edit, so the table cache would re-parse if the resolve ran.
    writeSurface("declared_a.glsl",
                 "// @property float density default=1\n"
                 "// @property float extra default=2\n");
    Rendering::NotifyShaderSourcesChanged();
    ASSERT_EQ(m_rs->Materials().RegisterMaterialFromDocument(guid, doc), mat);
    EXPECT_EQ(mat->GetDeclaredProperties(), table)
        << "an unchanged re-registration must not re-resolve the table";
    EXPECT_EQ(mat->GetDeclaredProperties()->Find("extra"), nullptr);

    m_rs->Materials().NotifyShaderSourceEdited(projectRoot / "declared_a.glsl");
    m_rs->Materials().DrainPendingShaderSourceEdits();
    ASSERT_NE(mat->GetDeclaredProperties(), nullptr);
    EXPECT_NE(mat->GetDeclaredProperties()->Find("extra"), nullptr)
        << "the shader-source edit re-applies the table with the recompile";

    doc.surfaceShader = "declared_b.glsl";
    ASSERT_EQ(m_rs->Materials().RegisterMaterialFromDocument(guid, doc), mat);
    ASSERT_NE(mat->GetDeclaredProperties(), nullptr);
    EXPECT_NE(mat->GetDeclaredProperties()->Find("glow"), nullptr)
        << "a surface reference change re-resolves on the registration";
    EXPECT_EQ(mat->GetDeclaredProperties()->Find("density"), nullptr);

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// ---- Fixed-function state on re-registration (.material hot-reload) ----
//
// `blend`, `zWrite` and `zTest` are the inputs to DeriveMaterialBlendState, whose
// output supplies the pipeline's color-blend attachment and its depth write/test
// flags. A hot-reload that edits one of them therefore has to rebuild the PSO, or
// the reload updates the document while the material keeps drawing with the old
// depth/blend state. Each case pins both halves: the recompile ran (version bump)
// and the live pipeline desc carries the newly authored state.
//
// The re-registration gate compares the DERIVED state rather than the three raw
// fields, so the last case pins the other direction: an edit the derivation
// discards must not spend a recompile.

TEST_F(MaterialPipelineCompilationTest, ZTestEditRebuildsThePipeline)
{
    MaterialDocument doc{};
    doc.materialName = "ZTestReload";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const uint32_t versionBefore = mat->GetVersion();
    const auto* before = m_device->LookupGraphicsPipeline(mat->GetGraphicsPipelineId());
    ASSERT_NE(before, nullptr);
    ASSERT_TRUE(before->DepthStencil.depthTestEnable);

    doc.zTest = false;
    ASSERT_EQ(m_rs->Materials().RegisterMaterialFromDocument(guid, doc), mat);

    EXPECT_GT(mat->GetVersion(), versionBefore) << "a zTest edit must recompile";
    const auto* after = m_device->LookupGraphicsPipeline(mat->GetGraphicsPipelineId());
    ASSERT_NE(after, nullptr);
    EXPECT_FALSE(after->DepthStencil.depthTestEnable)
        << "the rebuilt pipeline must carry the authored zTest";
}

TEST_F(MaterialPipelineCompilationTest, ZWriteEditRebuildsThePipeline)
{
    MaterialDocument doc{};
    doc.materialName = "ZWriteReload";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const uint32_t versionBefore = mat->GetVersion();
    const auto* before = m_device->LookupGraphicsPipeline(mat->GetGraphicsPipelineId());
    ASSERT_NE(before, nullptr);
    ASSERT_TRUE(before->DepthStencil.depthWriteEnable);

    doc.zWrite = false;
    ASSERT_EQ(m_rs->Materials().RegisterMaterialFromDocument(guid, doc), mat);

    EXPECT_GT(mat->GetVersion(), versionBefore) << "a zWrite edit must recompile";
    const auto* after = m_device->LookupGraphicsPipeline(mat->GetGraphicsPipelineId());
    ASSERT_NE(after, nullptr);
    EXPECT_FALSE(after->DepthStencil.depthWriteEnable)
        << "the rebuilt pipeline must carry the authored zWrite";
}

TEST_F(MaterialPipelineCompilationTest, BlendEquationEditRebuildsThePipeline)
{
    MaterialDocument doc{};
    doc.materialName = "BlendReload";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.alphaMode = MaterialAlphaMode::Blend;

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const uint32_t versionBefore = mat->GetVersion();
    const auto* before = m_device->LookupGraphicsPipeline(mat->GetGraphicsPipelineId());
    ASSERT_NE(before, nullptr);
    ASSERT_EQ(before->ColorBlend.attachments.size(), 1u);
    ASSERT_EQ(before->ColorBlend.attachments[0].dstColorBlendFactor,
              BlendFactor::OneMinusSrcAlpha);

    // Straight-alpha -> additive.
    MaterialBlendState additive{};
    additive.SrcColorFactor = MaterialBlendFactor::One;
    additive.DstColorFactor = MaterialBlendFactor::One;
    doc.blend = additive;
    ASSERT_EQ(m_rs->Materials().RegisterMaterialFromDocument(guid, doc), mat);

    EXPECT_GT(mat->GetVersion(), versionBefore) << "a blend-equation edit must recompile";
    const auto* after = m_device->LookupGraphicsPipeline(mat->GetGraphicsPipelineId());
    ASSERT_NE(after, nullptr);
    ASSERT_EQ(after->ColorBlend.attachments.size(), 1u);
    EXPECT_EQ(after->ColorBlend.attachments[0].srcColorBlendFactor, BlendFactor::One);
    EXPECT_EQ(after->ColorBlend.attachments[0].dstColorBlendFactor, BlendFactor::One)
        << "the rebuilt pipeline must carry the authored blend equation";
}

// A property value is uniform data, not pipeline state: it must not spend a
// recompile on every re-registration (runtime materials re-register per frame).
TEST_F(MaterialPipelineCompilationTest, PropertyEditDoesNotRebuildThePipeline)
{
    MaterialDocument doc{};
    doc.materialName = "PropertyReload";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.properties["roughness"] = 0.5f;

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const uint32_t versionBefore = mat->GetVersion();

    doc.properties["roughness"] = 0.25f;
    ASSERT_EQ(m_rs->Materials().RegisterMaterialFromDocument(guid, doc), mat);

    EXPECT_EQ(mat->GetVersion(), versionBefore)
        << "a property-value edit must not recompile the pipeline";
}

// `blend` is only consulted for Blend materials, so editing it on an Opaque one
// changes nothing the pipeline can see. This is why the gate compares the derived
// state and not the raw fields.
TEST_F(MaterialPipelineCompilationTest, BlendEditOnOpaqueDoesNotRebuildThePipeline)
{
    MaterialDocument doc{};
    doc.materialName = "OpaqueBlendReload";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const uint32_t versionBefore = mat->GetVersion();

    MaterialBlendState additive{};
    additive.SrcColorFactor = MaterialBlendFactor::One;
    additive.DstColorFactor = MaterialBlendFactor::One;
    doc.blend = additive;
    ASSERT_EQ(m_rs->Materials().RegisterMaterialFromDocument(guid, doc), mat);

    EXPECT_EQ(mat->GetVersion(), versionBefore)
        << "a blend edit an Opaque material's pipeline cannot see must not recompile";
}

// The drain runs FULL shaderc compiles on the serial frame-begin thread, so K
// materials sharing one edited surface must not all recompile inside a single
// BeginFrame (~250-500ms each cold — a K-compile stall is a visible freeze).
// kShaderEditRecompileBudgetPerFrame caps the per-drain work and carries the
// remainder; this pins both halves of that contract: one drain does NOT finish
// the set, and successive drains DO — with bystanders never touched.
TEST_F(MaterialPipelineCompilationTest, ShaderEditRecompilesAreBudgetedAcrossFrames)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_shader_edit_budget_" +
         std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot);

    // No mtime handling: the disk shaderpkg key hashes the CONTENT of the surface
    // the composer substitutes as a literal #include, so a same-tick rewrite keys
    // differently. Without content-keying, a same-tick rewrite could serve the old
    // package, the recompile would yield byte-identical SPIR-V and therefore an
    // unchanged pipeline id, and that reads as a budget failure rather than the
    // cache artifact it is.
    WriteSurface(projectRoot / "shared_edit.glsl", "vec3(0.0, 1.0, 0.0)");
    WriteSurface(projectRoot / "bystander.glsl", "vec3(0.5, 0.5, 0.5)");

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    // More materials on the shared surface than any sane per-frame budget.
    constexpr size_t kSharedCount = 5;
    std::vector<Material*> shared;
    std::vector<uint32_t> beforeIds;
    for (size_t i = 0; i < kSharedCount; ++i)
    {
        MaterialDocument doc{};
        doc.materialName = "BudgetTarget" + std::to_string(i);
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "shared_edit.glsl";
        Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
        ASSERT_NE(mat, nullptr);
        ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
        shared.push_back(mat);
        beforeIds.push_back(mat->GetGraphicsPipelineId().Value);
    }

    MaterialDocument bystanderDoc{};
    bystanderDoc.materialName = "BudgetBystander";
    bystanderDoc.lightingModel = "StandardPBR";
    bystanderDoc.surfaceShader = "bystander.glsl";
    Material* bystander =
        m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), bystanderDoc);
    ASSERT_NE(bystander, nullptr);
    ASSERT_TRUE(bystander->GetGraphicsPipelineId().IsValid());
    const uint32_t bystanderId = bystander->GetGraphicsPipelineId().Value;

    auto recompiledCount = [&]
    {
        size_t n = 0;
        for (size_t i = 0; i < shared.size(); ++i)
        {
            if (shared[i]->GetGraphicsPipelineId().Value != beforeIds[i])
                ++n;
        }
        return n;
    };

    WriteSurface(projectRoot / "shared_edit.glsl", "vec3(1.0, 0.0, 0.0) * 0.25"); // different length too
    m_rs->Materials().NotifyShaderSourceEdited(projectRoot / "shared_edit.glsl");

    // Drain 1: the budget must clip. Asserted as a range rather than the exact
    // constant so tuning the budget doesn't rewrite the test — what matters is
    // that progress is made AND the frame is not asked to do all K compiles.
    m_rs->Materials().DrainPendingShaderSourceEdits();
    const size_t afterFirst = recompiledCount();
    EXPECT_GT(afterFirst, 0u) << "the first drain must make progress, not defer everything";
    EXPECT_LT(afterFirst, kSharedCount)
        << "one drain must not run all " << kSharedCount << " compiles — that is the hitch this "
           "budget exists to bound";

    // Successive drains (i.e. following BeginFrames) must finish the carry. The
    // loop is bounded so a carry that never drains fails instead of hanging.
    size_t drains = 1;
    while (recompiledCount() < kSharedCount && drains < 32)
    {
        m_rs->Materials().DrainPendingShaderSourceEdits();
        ++drains;
    }
    EXPECT_EQ(recompiledCount(), kSharedCount)
        << "every material sharing the edited surface must end up recompiled (" << drains
        << " drains)";
    EXPECT_GT(drains, 1u) << "the carry must actually have spanned more than one drain";

    // Bystanders are untouched throughout, and the carry is empty: a further
    // drain is a no-op, not a re-run of the whole affected set.
    EXPECT_EQ(bystander->GetGraphicsPipelineId().Value, bystanderId)
        << "materials on other surfaces must never be recompiled by this lane";
    std::vector<uint32_t> settled;
    for (Material* mat : shared)
        settled.push_back(mat->GetGraphicsPipelineId().Value);
    m_rs->Materials().DrainPendingShaderSourceEdits();
    for (size_t i = 0; i < shared.size(); ++i)
    {
        EXPECT_EQ(shared[i]->GetGraphicsPipelineId().Value, settled[i])
            << "a drain with an empty carry and no new edits must do nothing (material " << i
            << ")";
    }

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// An INCLUDE edit — a file no material's spec names — must reach every material
// whose surface pulls it in transitively, and only those. The trigger matches
// the edited filename against each compile's recorded include closure; before
// closure recording existed, saving an include fired NOTHING (walk finding 6).
TEST_F(MaterialPipelineCompilationTest, IncludeEditPropagatesToMaterialsWhoseSurfacesIncludeIt)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_shader_include_edit_" +
         std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot);

    auto writeFile = [&](const char* file, const std::string& text)
    {
        const fs::path path = projectRoot / file;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good()) << "could not open " << path.string();
        out << text;
    };
    auto writeHelper = [&](const char* colorExpr)
    {
        writeFile("shared_helper.glsl",
                  std::string("vec3 SharedHelperColor() { return ") + colorExpr + "; }\n");
    };
    auto writeIncludingSurface = [&](const char* file)
    {
        writeFile(file,
                  "#include \"shared_helper.glsl\"\n"
                  "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
                  "    SurfaceOutput o = DefaultSurfaceOutput();\n"
                  "    o.baseColor = SharedHelperColor();\n"
                  "    return o;\n"
                  "}\n");
    };
    writeHelper("vec3(0.0, 1.0, 0.0)");
    writeIncludingSurface("inc_user_a.glsl");
    writeIncludingSurface("inc_user_b.glsl");
    writeFile("inc_bystander.glsl",
              "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
              "    SurfaceOutput o = DefaultSurfaceOutput();\n"
              "    o.baseColor = vec3(0.5, 0.5, 0.5);\n"
              "    return o;\n"
              "}\n");

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    Material* matA = RegisterOn("IncUserA", "inc_user_a.glsl");
    Material* matB = RegisterOn("IncUserB", "inc_user_b.glsl");
    Material* bystander = RegisterOn("IncBystander", "inc_bystander.glsl");
    ASSERT_TRUE(matA && matB && bystander);
    const uint32_t idA1 = matA->GetGraphicsPipelineId().Value;
    const uint32_t idB1 = matB->GetGraphicsPipelineId().Value;
    const uint32_t idBystander = bystander->GetGraphicsPipelineId().Value;

    // Edit the INCLUDE. Neither material's spec names it — only the recorded
    // closure can route this. Budget-paced: drain until the carry settles.
    writeHelper("vec3(1.0, 0.0, 0.0) * 0.25");
    m_rs->Materials().NotifyShaderSourceEdited(projectRoot / "shared_helper.glsl");
    for (size_t drains = 0; drains < 32; ++drains)
    {
        m_rs->Materials().DrainPendingShaderSourceEdits();
        if (matA->GetGraphicsPipelineId().Value != idA1
            && matB->GetGraphicsPipelineId().Value != idB1)
            break;
    }
    EXPECT_NE(matA->GetGraphicsPipelineId().Value, idA1)
        << "material A's surface includes the edited helper — it must recompile";
    EXPECT_NE(matB->GetGraphicsPipelineId().Value, idB1)
        << "material B's surface includes the edited helper — it must recompile";
    EXPECT_EQ(bystander->GetGraphicsPipelineId().Value, idBystander)
        << "a material whose closure does not contain the edited file must not recompile";

    // An edit to a file in NO closure fires nothing.
    const uint32_t idA2 = matA->GetGraphicsPipelineId().Value;
    const uint32_t idB2 = matB->GetGraphicsPipelineId().Value;
    writeFile("orphan_helper.glsl", "vec3 OrphanColor() { return vec3(1.0); }\n");
    m_rs->Materials().NotifyShaderSourceEdited(projectRoot / "orphan_helper.glsl");
    m_rs->Materials().DrainPendingShaderSourceEdits();
    m_rs->Materials().DrainPendingShaderSourceEdits();
    EXPECT_EQ(matA->GetGraphicsPipelineId().Value, idA2);
    EXPECT_EQ(matB->GetGraphicsPipelineId().Value, idB2);
    EXPECT_EQ(bystander->GetGraphicsPipelineId().Value, idBystander)
        << "an edit outside every closure must recompile nothing";

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// A SECOND save of the same file while the first save's recompiles are still
// carried across budgeted frames.
//
// By then most affected entries are already out of the cache — the first sweep
// dropped them and their materials have not had their budgeted turn yet — so a
// requeue driven by "which entries did this sweep drop" would name only the
// handful recompiled in between. The carry is REPLACED by the newest save's
// affected set, so the rest would be dropped from the queue while still holding
// their pre-edit pipelines, with nothing left to disturb them.
//
// The requeue is driven by the closure ROWS instead, which outlive the entries.
// Each material gets its own surface so each has its own source identity;
// materials sharing one identity would hide the hazard, because the first one
// recompiled repopulates the entry the others would then be found through.
TEST_F(MaterialPipelineCompilationTest, RepeatEditMidCarry_StillRequeuesSweptMaterials)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_shader_repeat_edit_" +
         std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot);

    auto writeFile = [&](const std::string& file, const std::string& text)
    {
        const fs::path path = projectRoot / file;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good()) << "could not open " << path.string();
        out << text;
    };
    auto writeHelper = [&](const char* colorExpr)
    {
        writeFile("carry_helper.glsl",
                  std::string("vec3 CarryHelperColor() { return ") + colorExpr + "; }\n");
    };

    // More materials than two budgeted frames can finish, each on its own surface.
    constexpr size_t kCount = 5;
    static_assert(kCount > 4, "must exceed 2x the per-frame recompile budget");
    writeHelper("vec3(0.0, 1.0, 0.0)");
    for (size_t i = 0; i < kCount; ++i)
    {
        writeFile("carry_surface_" + std::to_string(i) + ".glsl",
                  "#include \"carry_helper.glsl\"\n"
                  "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
                  "    SurfaceOutput o = DefaultSurfaceOutput();\n"
                  "    o.baseColor = CarryHelperColor();\n"
                  "    return o;\n"
                  "}\n");
    }

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    std::vector<Material*> riders;
    std::vector<uint32_t> beforeIds;
    for (size_t i = 0; i < kCount; ++i)
    {
        MaterialDocument doc{};
        doc.materialName = "CarryRider" + std::to_string(i);
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "carry_surface_" + std::to_string(i) + ".glsl";
        Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
        ASSERT_NE(mat, nullptr);
        ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
        riders.push_back(mat);
        beforeIds.push_back(mat->GetGraphicsPipelineId().Value);
    }

    auto recompiledCount = [&]
    {
        size_t n = 0;
        for (size_t i = 0; i < riders.size(); ++i)
        {
            if (riders[i]->GetGraphicsPipelineId().Value != beforeIds[i])
                ++n;
        }
        return n;
    };

    // Save 1: the budget clips, leaving materials carried whose entries are gone.
    writeHelper("vec3(1.0, 0.0, 0.0) * 0.25");
    m_rs->Materials().NotifyShaderSourceEdited(projectRoot / "carry_helper.glsl");
    m_rs->Materials().DrainPendingShaderSourceEdits();
    const size_t afterFirst = recompiledCount();
    ASSERT_GT(afterFirst, 0u) << "the first drain must make progress";
    ASSERT_LT(afterFirst, kCount)
        << "the first drain must leave materials carried, or this test proves nothing";

    // Save 2, mid-carry. This replaces the carry outright, so the new affected
    // set has to name the materials whose entries the first sweep already took.
    writeHelper("vec3(0.0, 0.0, 1.0) * 0.5");
    m_rs->Materials().NotifyShaderSourceEdited(projectRoot / "carry_helper.glsl");
    for (size_t drains = 0; drains < 32 && recompiledCount() < kCount; ++drains)
        m_rs->Materials().DrainPendingShaderSourceEdits();

    EXPECT_EQ(recompiledCount(), kCount)
        << "every material on the edited include must end up recompiled — including the ones "
           "whose cache entries the FIRST save had already swept";

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// Opening a different project in the same process must drop the SPIR-V the old
// project put in the in-memory cache. Entries are keyed by PATH, not by content,
// so the new project can author the same relative surface reference and — with
// the old entries retained — be served the old project's bytes for the rest of
// the session.
TEST_F(MaterialPipelineCompilationTest, ProjectSwitchDropsRetainedShaderCache)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_shader_project_switch_" +
         std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot);

    auto writeSurface = [&](const char* colorExpr)
    {
        const fs::path path = projectRoot / "switch_me.glsl";
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good()) << "could not open " << path.string();
        out << "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
               "    SurfaceOutput o = DefaultSurfaceOutput();\n"
               "    o.baseColor = "
            << colorExpr
            << ";\n"
               "    return o;\n"
               "}\n";
    };

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};

    MaterialDocument doc{};
    doc.materialName = "SwitchRider";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "switch_me.glsl";

    writeSurface("vec3(0.0, 1.0, 0.0)"); // project A's file
    m_rs->Materials().SetMaterialBuildContext(ctx);
    Material* matA = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(matA, nullptr);
    ASSERT_TRUE(matA->GetGraphicsPipelineId().IsValid());
    const uint32_t idA = matA->GetGraphicsPipelineId().Value;

    // Project B has a DIFFERENT file at the same relative path — the case a
    // path-keyed entry cannot distinguish on its own.
    writeSurface("vec3(1.0, 0.0, 0.0) * 0.25");
    m_rs->Materials().OnProjectSwitched();
    // The editor re-derives the build context from the new workspace root right
    // after the switch; without that the reset alone leaves nothing able to compile.
    m_rs->Materials().SetMaterialBuildContext(ctx);

    Material* matB = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(matB, nullptr);
    ASSERT_TRUE(matB->GetGraphicsPipelineId().IsValid());
    EXPECT_NE(matB->GetGraphicsPipelineId().Value, idA)
        << "a material registered after a project switch must compile the new project's source, "
           "not be served the previous project's retained SPIR-V";

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// Two materials in DIFFERENT directories can author the SAME surface filename and
// resolve to two different files, so an edit to one's private helper must recompile
// that one and leave the co-rider alone. Each surface resolves in its material's own
// directory, so the requeue probe folds that directory into the source identity it
// looks up; a probe that dropped it would collapse both materials onto one identity
// and the co-rider would ride along.
//
// Registration cannot supply the asset path headlessly: MaterialSystem derives it
// from the asset database (needs an initialized EngineCore) or from the material
// compiler's record (needs a live engine), and this fixture has neither. Without
// the TestFactory seam every material here carries an EMPTY path, so its identity has
// no directory either and a probe could never tell the two files apart — which is
// exactly why a mutation blanking the probe's asset path left the whole suite green.
TEST_F(MaterialPipelineCompilationTest, SameNamedSurfaceInTwoDirs_RequeueOnlyTheEditedRider)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_shader_twodir_" +
         std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    const fs::path dirA = projectRoot / "matA";
    const fs::path dirB = projectRoot / "matB";
    fs::create_directories(dirA);
    fs::create_directories(dirB);

    auto write = [](const fs::path& path, const std::string& text)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good()) << "could not open " << path.string();
        out << text;
    };
    // One surface FILENAME, two files, each pulling in its own private helper — so
    // a helper edit can only route through the recorded closure row, never through
    // a spec's own reference.
    static constexpr const char* kSurfaceBody =
        "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
        "    SurfaceOutput o = DefaultSurfaceOutput();\n"
        "    o.baseColor = TwoDirColor();\n"
        "    return o;\n"
        "}\n";
    write(dirA / "helper_a.glsl", "vec3 TwoDirColor() { return vec3(0.0, 1.0, 0.0); }\n");
    write(dirB / "helper_b.glsl", "vec3 TwoDirColor() { return vec3(0.0, 0.0, 1.0); }\n");
    write(dirA / "twodir_surface.glsl",
          std::string("#include \"helper_a.glsl\"\n") + kSurfaceBody);
    write(dirB / "twodir_surface.glsl",
          std::string("#include \"helper_b.glsl\"\n") + kSurfaceBody);

    // Neither surface sits at a project ROOT: shader resolution is
    // directory-local, so the only way to reach one is through the owning
    // material's own directory. That is also why the path-less first registration
    // below cannot compose — and why no row keyed on the empty directory is ever
    // recorded, leaving the per-directory rows as the only ones in play.
    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    MaterialDocument doc{};
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "twodir_surface.glsl";

    auto registerIn = [&](const char* name, const fs::path& materialAssetPath) -> Material*
    {
        MaterialDocument d = doc;
        d.materialName = name;
        const GUID guid = GUID::Generate();
        Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, d);
        if (!mat)
            return nullptr;
        EXPECT_FALSE(mat->GetGraphicsPipelineId().IsValid())
            << "with no asset path the surface cannot resolve at all — the compose failure here "
               "is what guarantees no empty-path closure row exists to mask the probe";
        // The row the probe must match is recorded from the key
        // CompileMaterialPipeline builds, so the asset path has to be on the
        // material BEFORE that build — seam, then recompile.
        Material::TestFactory::SetMaterialAssetPath(*mat, materialAssetPath);
        m_rs->Materials().RecompileMaterialPipeline(guid, d);
        return mat;
    };
    Material* matA = registerIn("TwoDirA", dirA / "a.material");
    Material* matB = registerIn("TwoDirB", dirB / "b.material");
    ASSERT_TRUE(matA != nullptr && matB != nullptr);
    ASSERT_TRUE(matA->GetGraphicsPipelineId().IsValid());
    ASSERT_TRUE(matB->GetGraphicsPipelineId().IsValid());
    const uint32_t idA1 = matA->GetGraphicsPipelineId().Value;
    const uint32_t idB1 = matB->GetGraphicsPipelineId().Value;
    ASSERT_NE(idA1, idB1)
        << "the two materials must have compiled DIFFERENT surfaces, or the asset path never "
           "entered the identity and this test proves nothing";

    // Edit A's private helper. Neither spec names it; only A's closure row can
    // route it, and only A's row may match.
    write(dirA / "helper_a.glsl", "vec3 TwoDirColor() { return vec3(1.0, 0.0, 0.0) * 0.25; }\n");
    m_rs->Materials().NotifyShaderSourceEdited(dirA / "helper_a.glsl");
    for (size_t drains = 0; drains < 32; ++drains)
    {
        m_rs->Materials().DrainPendingShaderSourceEdits();
        if (matA->GetGraphicsPipelineId().Value != idA1)
            break;
    }
    EXPECT_NE(matA->GetGraphicsPipelineId().Value, idA1)
        << "the material whose surface includes the edited helper must recompile";
    EXPECT_EQ(matB->GetGraphicsPipelineId().Value, idB1)
        << "the co-rider resolves a DIFFERENT file of the same name — it must not recompile";

    // ...and symmetrically, so neither result is an artifact of row iteration order.
    const uint32_t idA2 = matA->GetGraphicsPipelineId().Value;
    write(dirB / "helper_b.glsl", "vec3 TwoDirColor() { return vec3(1.0, 1.0, 0.0) * 0.5; }\n");
    m_rs->Materials().NotifyShaderSourceEdited(dirB / "helper_b.glsl");
    for (size_t drains = 0; drains < 32; ++drains)
    {
        m_rs->Materials().DrainPendingShaderSourceEdits();
        if (matB->GetGraphicsPipelineId().Value != idB1)
            break;
    }
    EXPECT_NE(matB->GetGraphicsPipelineId().Value, idB1)
        << "B's own helper edit must reach B";
    EXPECT_EQ(matA->GetGraphicsPipelineId().Value, idA2)
        << "A must not ride along on B's helper edit either";

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// The common case the directory stays out of: one surface at a project root, used by
// materials in two directories. Both carry one source identity, so the one closure row
// that identity records holds the surface's helper, and an edit to the helper must
// reach every material on the surface. The requeue probe builds each material's
// identity with MakeShaderSourceKey, as the compile does; a probe that keyed it any
// other way would name no row and neither material would recompile. The materials
// share one cache entry, so the edit composes the surface once, not once per material.
TEST_F(MaterialPipelineCompilationTest, RootResolvedSurfaceHelperEdit_RequeuesEveryMaterialOnIt)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_shader_shared_root_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    const fs::path dirA = projectRoot / "Data" / "planes";
    const fs::path dirB = projectRoot / "Data" / "ground";
    fs::create_directories(dirA);
    fs::create_directories(dirB);

    auto write = [](const fs::path& path, const std::string& text)
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good()) << "could not open " << path.string();
        out << text;
    };
    write(projectRoot / "shared_helper.glsl", "vec3 SharedColor() { return vec3(0.0, 1.0, 0.0); }\n");
    write(projectRoot / "shared_surface.glsl", "#include \"shared_helper.glsl\"\n"
                                               "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
                                               "    SurfaceOutput o = DefaultSurfaceOutput();\n"
                                               "    o.baseColor = SharedColor();\n"
                                               "    return o;\n"
                                               "}\n");

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    MaterialDocument doc{};
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "shared_surface.glsl";

    // The asset path goes on through the TestFactory seam before the recompile that
    // records the closure row, as in SameNamedSurfaceInTwoDirs_RequeueOnlyTheEditedRider.
    auto registerIn = [&](const char* name, const fs::path& materialAssetPath) -> Material*
    {
        MaterialDocument d = doc;
        d.materialName = name;
        const GUID guid = GUID::Generate();
        Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, d);
        if (!mat)
            return nullptr;
        Material::TestFactory::SetMaterialAssetPath(*mat, materialAssetPath);
        m_rs->Materials().RecompileMaterialPipeline(guid, d);
        return mat;
    };
    Material* matA = registerIn("SharedA", dirA / "a.material");
    Material* matB = registerIn("SharedB", dirB / "b.material");
    ASSERT_TRUE(matA != nullptr && matB != nullptr);
    ASSERT_TRUE(matA->GetGraphicsPipelineId().IsValid());
    ASSERT_TRUE(matB->GetGraphicsPipelineId().IsValid());
    const uint32_t idA1 = matA->GetGraphicsPipelineId().Value;
    const uint32_t idB1 = matB->GetGraphicsPipelineId().Value;

    write(projectRoot / "shared_helper.glsl", "vec3 SharedColor() { return vec3(1.0, 0.0, 0.0) * 0.25; }\n");
    std::vector<std::string> lines;
    {
        TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Debug);
        m_rs->Materials().NotifyShaderSourceEdited(projectRoot / "shared_helper.glsl");
        for (size_t drains = 0; drains < 32; ++drains)
        {
            m_rs->Materials().DrainPendingShaderSourceEdits();
            if (matA->GetGraphicsPipelineId().Value != idA1 && matB->GetGraphicsPipelineId().Value != idB1)
                break;
        }
    }
    EXPECT_NE(matA->GetGraphicsPipelineId().Value, idA1) << "a material on the edited helper's surface must recompile";
    EXPECT_NE(matB->GetGraphicsPipelineId().Value, idB1)
        << "the second material shares the surface's identity, so the same edit must reach it";
    const auto composes = std::count_if(lines.begin(), lines.end(), [](const std::string& line)
                                        { return line.find("ShaderComposer: surface 'shared_surface.glsl' ->") != std::string::npos; });
    EXPECT_EQ(composes, 1) << "both materials share one cache entry, so the edit composes the surface once";

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// Materials in different directories on one root-resolved surface share a source
// identity, so the variant key is all that keeps their programs apart. A user keyword
// the surface reads changes the program, and must reach only the material that sets it.
TEST_F(MaterialPipelineCompilationTest, RootResolvedSurface_UserKeywordKeepsItsOwnProgram)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_shader_shared_keyword_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot / "Data" / "tinted");
    fs::create_directories(projectRoot / "Data" / "plain");
    {
        std::ofstream out(projectRoot / "keyword_surface.glsl", std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good());
        out << "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
               "    SurfaceOutput o = DefaultSurfaceOutput();\n"
               "#ifdef GE_USER_TINT\n"
               "    o.baseColor = vec3(1.0, 0.0, 0.0);\n"
               "#endif\n"
               "    return o;\n"
               "}\n";
    }

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    ASSERT_EQ(MakeShaderSourceKey("keyword_surface.glsl", "", projectRoot / "Data" / "tinted" / "a.material"),
              MakeShaderSourceKey("keyword_surface.glsl", "", projectRoot / "Data" / "plain" / "b.material"))
        << "the surface resolves through the project root, so both materials name one source";

    // Registration compiles through the shared cache: the second material finds the
    // first one's entries, and only its variant key can send it to a program of its own.
    MaterialDocument doc{};
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "keyword_surface.glsl";
    doc.materialName = "Tinted";
    doc.keywords = {"TINT"};
    Material* tinted = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    doc.materialName = "Plain";
    doc.keywords.clear();
    Material* plain = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_TRUE(tinted != nullptr && plain != nullptr);
    ASSERT_TRUE(tinted->GetGraphicsPipelineId().IsValid());
    ASSERT_TRUE(plain->GetGraphicsPipelineId().IsValid());
    EXPECT_NE(tinted->GetGraphicsPipelineId().Value, plain->GetGraphicsPipelineId().Value)
        << "the keyword changes the compiled program, so the two materials must not share one";

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// The variant key folds the lighting model's case, so two materials on one
// root-resolved surface that spell the model differently share a key and so a
// program. The program must then be the one both spellings mean: the parse gives
// the model one spelling, and the LIGHTING_MODEL_* define comes from it.
TEST_F(MaterialPipelineCompilationTest, RootResolvedSurface_LightingModelSpellingComposesOneProgram)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_shader_shared_lighting_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot / "A");
    fs::create_directories(projectRoot / "B");
    std::ofstream(projectRoot / "lm_surface.glsl")
        << "SurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n";

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    auto parse = [](const fs::path& path, const std::string& lightingModel)
    {
        const std::string json = R"({"schemaVersion": 2, "lightingModel": ")" + lightingModel
                               + R"(", "surfaceShader": "lm_surface.glsl"})";
        MaterialAsset asset(GUID::Generate(), path);
        EXPECT_TRUE(asset.LoadFromData(std::vector<uint8_t>(json.begin(), json.end())));
        return asset.GetDocument();
    };
    const fs::path pathA = projectRoot / "A" / "a.material";
    const fs::path pathB = projectRoot / "B" / "b.material";
    const MaterialDocument a = parse(pathA, "StandardPBR");
    const MaterialDocument b = parse(pathB, "standardpbr");
    Material* matA = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), a);
    Material* matB = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), b);
    ASSERT_TRUE(matA != nullptr && matB != nullptr);
    ASSERT_EQ(matA->GetVariantKey(), matB->GetVariantKey());
    ASSERT_EQ(MakeShaderSourceKey(a.surfaceShader, "", pathA), MakeShaderSourceKey(b.surfaceShader, "", pathB));

    const auto builtA = BuildMaterialToShaderPackage(a, pathA, "LmA", ctx, ShaderSourceKind::SpirV, MaterialKeyword::None);
    const auto builtB = BuildMaterialToShaderPackage(b, pathB, "LmB", ctx, ShaderSourceKind::SpirV, MaterialKeyword::None);
    EXPECT_EQ(builtA.composedDefines, builtB.composedDefines)
        << "one in-memory cache key serves both materials, so both spellings must compose one program";

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// A material that has never built anything has NO closure row, so the identity
// match cannot name it: the requeue's direct surface / vertex-modifier reference
// check is the only thing that can reach it. That is the path the inspector's
// "Recompile Shader" button rides — it calls NotifyShaderSourceEdited with the
// authored surface string — and the button's own hint promises it covers edits the
// watcher missed.
//
// The repro has to be a COMPOSE failure, not a compile failure. A bad
// EvaluateSurface signature errors inside the compile service, which records the
// closure it resolved anyway (ShaderCompilationCacheClosureTest.
// FailedCompile_RecordsClosureOfPresentButBrokenInclude), and the identity match
// would then subsume the direct check. An authored surface that does not RESOLVE
// fails in ShaderComposer before any dependency is recorded.
TEST_F(MaterialPipelineCompilationTest, NeverCompiledMaterial_RequeuedByDirectSurfaceReference)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_shader_late_surface_" +
         std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot);

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    MaterialDocument doc{};
    doc.materialName = "LateSurfaceRider";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "arrives_late.glsl";

    // Register with the surface file ABSENT. An authored surface that does not
    // resolve is a hard compose failure, so nothing is composed and no dependency
    // is recorded: the material exists with no pipeline and no closure row.
    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_FALSE(mat->GetGraphicsPipelineId().IsValid())
        << "an unresolved authored surface must fail the build, or a closure row exists and this "
           "test cannot isolate the direct-reference check";

    // The author's fix: the file appears. Only the direct spec reference can
    // requeue this material — no row exists to name its identity.
    {
        std::ofstream out(projectRoot / "arrives_late.glsl", std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good());
        out << "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
               "    SurfaceOutput o = DefaultSurfaceOutput();\n"
               "    o.baseColor = vec3(0.0, 1.0, 0.0);\n"
               "    return o;\n"
               "}\n";
    }
    m_rs->Materials().NotifyShaderSourceEdited(projectRoot / "arrives_late.glsl");
    m_rs->Materials().DrainPendingShaderSourceEdits();
    EXPECT_TRUE(mat->GetGraphicsPipelineId().IsValid())
        << "a material that never compiled must still be requeued by its own authored surface "
           "reference — that is what the inspector's Recompile Shader button depends on";

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// The project switch clears the compiled entries but must NOT clear the closure
// ROWS. SetProjectFolder does not tear down the material registry, so every
// material registered before the switch survives holding a live pipeline, and
// re-registration only recompiles when pipeline-affecting state changed — which for
// a primitive or the default material it has not. With their rows gone, an adapter
// / engine-include / transitive-helper edit can name no identity at all, and the
// direct filename check by construction cannot fire for a file no spec references,
// so the include-edit trigger is dead for those materials for the rest of the
// session. Reachable on an ORDINARY startup: EditorApplication::Initialize
// auto-loads the last project through SetProjectFolder.
TEST_F(MaterialPipelineCompilationTest, ProjectSwitchKeepsClosureRowsForSurvivingMaterials)
{
    namespace fs = std::filesystem;
    const fs::path projectRoot =
        fs::temp_directory_path() /
        ("ge_shader_switch_rows_" +
         std::to_string(::testing::UnitTest::GetInstance()->random_seed()));
    fs::create_directories(projectRoot);

    auto writeFile = [&](const char* file, const std::string& text)
    {
        const fs::path path = projectRoot / file;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(out.good()) << "could not open " << path.string();
        out << text;
    };
    auto writeHelper = [&](const char* colorExpr)
    {
        writeFile("switch_helper.glsl",
                  std::string("vec3 SwitchHelperColor() { return ") + colorExpr + "; }\n");
    };
    writeHelper("vec3(0.0, 1.0, 0.0)");
    writeFile("switch_rider.glsl",
              "#include \"switch_helper.glsl\"\n"
              "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
              "    SurfaceOutput o = DefaultSurfaceOutput();\n"
              "    o.baseColor = SwitchHelperColor();\n"
              "    return o;\n"
              "}\n");

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_shaderDir;
    ctx.CacheRoot = projectRoot / ".Cache" / "Shaders";
    ctx.IncludeDirs = {m_shaderDir};
    ctx.ProjectRoots = {projectRoot};
    m_rs->Materials().SetMaterialBuildContext(ctx);

    MaterialDocument doc{};
    doc.materialName = "SwitchSurvivor";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "switch_rider.glsl";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const uint32_t idBefore = mat->GetGraphicsPipelineId().Value;

    // The switch. The material is neither re-registered nor recompiled — exactly
    // the survivor this test is about. The editor re-derives the build context from
    // the new workspace root right afterwards.
    m_rs->Materials().OnProjectSwitched();
    m_rs->Materials().SetMaterialBuildContext(ctx);
    ASSERT_EQ(mat->GetGraphicsPipelineId().Value, idBefore)
        << "the switch must leave the survivor's pipeline alone, or it is not a survivor";

    // An INCLUDE edit: no spec names this file, so the closure row is the only
    // route. If the switch dropped the row, nothing fires.
    writeHelper("vec3(1.0, 0.0, 0.0) * 0.25");
    m_rs->Materials().NotifyShaderSourceEdited(projectRoot / "switch_helper.glsl");
    for (size_t drains = 0; drains < 32; ++drains)
    {
        m_rs->Materials().DrainPendingShaderSourceEdits();
        if (mat->GetGraphicsPipelineId().Value != idBefore)
            break;
    }
    EXPECT_NE(mat->GetGraphicsPipelineId().Value, idBefore)
        << "a material that survived the project switch must still be reachable by an include "
           "edit — its closure row has to outlive the switch";

    std::error_code ec;
    fs::remove_all(projectRoot, ec);
}

// ---- Hot-reload propagation tests ----
// Verify that EvictTextureCacheEntry walks the tracked material refs, resets
// stale bindless indices, queues re-binds, and clears the tracking maps.

class TextureHotReloadPropagationTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_device = SharedHeadlessDevice();
        if (!m_device)
            GTEST_SKIP() << "No Vulkan device available";
        m_rs = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_rs->Initialize(m_device));
    }

    void TearDown() override
    {
        if (m_rs)
            m_rs->Shutdown();
    }

    Material* MakeMaterial(const GUID& guid, const char* name = "HotReloadTest")
    {
        MaterialDocument doc{};
        doc.materialName = name;
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "surfaces/standard_surface.glsl";
        return m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    }

    IDevice* m_device = nullptr;
    std::unique_ptr<RenderServices> m_rs;
};

TEST_F(TextureHotReloadPropagationTest, EvictResetsMaterialBindlessIndexToDefault)
{
    GUID matGuid = GUID::Generate();
    GUID texGuid = GUID::Generate();
    StringId slot = "albedoMap"_sid;

    Material* mat = MakeMaterial(matGuid);
    ASSERT_NE(mat, nullptr);

    // Stash the bindless default for this slot so we can compare against it.
    const uint32_t defaultIdx = mat->GetBindlessTextureIndex(slot);

    // Simulate a real binding: a non-default bindless index points at the
    // texture's slot in the bindless heap. Track the (mat, slot) -> texGuid
    // edge so eviction finds this material.
    constexpr uint32_t kFakeBindlessIdx = 42u;
    mat->SetBindlessTextureIndex(slot, kFakeBindlessIdx);
    ASSERT_EQ(mat->GetBindlessTextureIndex(slot), kFakeBindlessIdx);
    m_rs->Textures().TrackMaterialTextureRefForTesting(matGuid, slot, texGuid);

    m_rs->Textures().Evict(texGuid);

    // Material's bindless index must be reset to the slot's default —
    // sampling from the stale index after the GPU handle was destroyed
    // would read garbage from the parked bindless slot.
    EXPECT_EQ(mat->GetBindlessTextureIndex(slot), defaultIdx);
}

TEST_F(TextureHotReloadPropagationTest, RebindRemovesPreviousReverseEntry)
{
    GUID matGuid = GUID::Generate();
    GUID texA = GUID::Generate();
    GUID texB = GUID::Generate();
    StringId slot = "albedoMap"_sid;

    Material* mat = MakeMaterial(matGuid);
    ASSERT_NE(mat, nullptr);

    m_rs->Textures().TrackMaterialTextureRefForTesting(matGuid, slot, texA);
    EXPECT_EQ(m_rs->Textures().CountMaterialsReferencingTextureForTesting(texA), 1u);

    // Rebind same slot to a different texture. The previous (mat, slot) entry
    // under texA must be removed so a later eviction of texA doesn't try to
    // "rebind" a slot that has moved on.
    m_rs->Textures().TrackMaterialTextureRefForTesting(matGuid, slot, texB);
    EXPECT_EQ(m_rs->Textures().CountMaterialsReferencingTextureForTesting(texA), 0u);
    EXPECT_EQ(m_rs->Textures().CountMaterialsReferencingTextureForTesting(texB), 1u);
}

// Evicting a texture three materials share queues a rebind for every one of them
// and keeps the (material, slot) -> texture references, so the rebind sweep finds
// them and a second eviction during the reload re-triggers. The pending-bind count
// is the scene-wide companion to IsMaterialTextureBindingComplete, and the number
// get_editor_state / take_screenshot report: a capture taken while any bind is
// outstanding renders bindless defaults for those materials, which on screen is
// indistinguishable from a material that never binds at all.
TEST_F(TextureHotReloadPropagationTest, EvictQueuesARebindForEveryReferencingMaterialAndKeepsTheReferences)
{
    auto& textures = m_rs->Textures();
    EXPECT_EQ(textures.PendingMaterialTextureBindCount(), 0u)
        << "no decode in flight must report a settled frame";

    GUID texGuid = GUID::Generate();
    StringId slot = "albedoMap"_sid;
    constexpr size_t kMatCount = 3;
    GUID mats[kMatCount];
    for (size_t i = 0; i < kMatCount; ++i)
    {
        mats[i] = GUID::Generate();
        ASSERT_NE(MakeMaterial(mats[i]), nullptr);
        textures.TrackMaterialTextureRefForTesting(mats[i], slot, texGuid);
    }
    // A tracked edge is not a pending decode: these materials are bound.
    EXPECT_EQ(textures.PendingMaterialTextureBindCount(), 0u);
    EXPECT_EQ(textures.CountMaterialsReferencingTextureForTesting(texGuid), kMatCount);
    for (size_t i = 0; i < kMatCount; ++i)
        EXPECT_TRUE(textures.IsMaterialTextureBindingComplete(mats[i]));

    // Eviction re-queues one bind per (material, slot) edge, so the world-wide
    // count and the per-material answers must agree about the same window.
    textures.Evict(texGuid);
    EXPECT_EQ(textures.PendingMaterialTextureBindCount(), kMatCount);
    EXPECT_EQ(textures.PendingMaterialTextureCount(), 1u) << "three bindings wait on one texture";
    for (size_t i = 0; i < kMatCount; ++i)
    {
        EXPECT_FALSE(textures.IsMaterialTextureBindingComplete(mats[i]))
            << "Material " << i << " is pending, so the count must not read settled";
        GUID readBack{};
        EXPECT_TRUE(textures.MaterialTextureRefForTesting(mats[i], slot, readBack));
        EXPECT_EQ(readBack, texGuid) << "eviction must keep material " << i << "'s reference for the rebind";
    }
    EXPECT_EQ(textures.CountMaterialsReferencingTextureForTesting(texGuid), kMatCount);
}

// Audit follow-up 1.6: a `.material` hot-reload that drops a texture slot
// must unbind the previous handle. Before this fix, ApplyDocumentToMaterial
// reset transforms/properties on re-Register but left `m_Textures` and the
// bindless index untouched — the dropped slot kept sampling the stale
// texture. RegisterMaterialFromDocument now sweeps slots that are no longer
// in the new doc and resets them to bindless defaults.
TEST_F(TextureHotReloadPropagationTest, ReregisterDroppingSlotClearsBinding)
{
    GUID matGuid = GUID::Generate();
    GUID texA = GUID::Generate();
    GUID texB = GUID::Generate();
    const StringId albedo = "albedoMap"_sid;
    const StringId normal = "normalMap"_sid;

    Material* mat = MakeMaterial(matGuid);
    ASSERT_NE(mat, nullptr);

    const uint32_t defaultAlbedoIdx = mat->GetBindlessTextureIndex(albedo);
    const uint32_t defaultNormalIdx = mat->GetBindlessTextureIndex(normal);

    // Simulate "previously bound" slots: handle, bindless index, ref-tracking.
    TextureHandle fakeAlbedo(101, 1);
    TextureHandle fakeNormal(102, 1);
    mat->SetTexture(albedo, fakeAlbedo);
    mat->SetTexture(normal, fakeNormal);
    mat->SetBindlessTextureIndex(albedo, 50u);
    mat->SetBindlessTextureIndex(normal, 51u);
    m_rs->Textures().TrackMaterialTextureRefForTesting(matGuid, albedo, texA);
    m_rs->Textures().TrackMaterialTextureRefForTesting(matGuid, normal, texB);
    ASSERT_TRUE(mat->GetTexture(albedo).IsValid());
    ASSERT_TRUE(mat->GetTexture(normal).IsValid());

    // Re-register with a doc that has no texture slots — both bindings must
    // be cleared, not silently retained.
    MaterialDocument doc{};
    doc.materialName = "ClearTest";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    Material* same = m_rs->Materials().RegisterMaterialFromDocument(matGuid, doc);
    EXPECT_EQ(same, mat);

    EXPECT_FALSE(mat->GetTexture(albedo).IsValid())
        << "Dropped slot must be unbound on re-register";
    EXPECT_FALSE(mat->GetTexture(normal).IsValid())
        << "Dropped slot must be unbound on re-register";
    EXPECT_EQ(mat->GetBindlessTextureIndex(albedo), defaultAlbedoIdx)
        << "Bindless index for dropped slot must revert to default";
    EXPECT_EQ(mat->GetBindlessTextureIndex(normal), defaultNormalIdx);
    EXPECT_EQ(m_rs->Textures().CountMaterialsReferencingTextureForTesting(texA), 0u)
        << "Reverse ref for dropped slot must be erased";
    EXPECT_EQ(m_rs->Textures().CountMaterialsReferencingTextureForTesting(texB), 0u);
}

// Companion: a re-Register that keeps the slot in the doc with an embedded-image
// reference (kEmbeddedTexturePrefix + N) must NOT clear the existing binding —
// ResolveEmbeddedTextures re-binds those after RegisterMaterialFromDocument returns.
TEST_F(TextureHotReloadPropagationTest, ReregisterKeepingSlotPreservesBinding)
{
    GUID matGuid = GUID::Generate();
    GUID texA = GUID::Generate();
    const StringId albedo = "albedoMap"_sid;

    Material* mat = MakeMaterial(matGuid);
    ASSERT_NE(mat, nullptr);

    TextureHandle fakeAlbedo(101, 1);
    mat->SetTexture(albedo, fakeAlbedo);
    mat->SetBindlessTextureIndex(albedo, 50u);
    m_rs->Textures().TrackMaterialTextureRefForTesting(matGuid, albedo, texA);

    // New doc keeps the slot with an embedded-style reference; the
    // texture-resolve loop skips embedded refs (null GUID), so the binding
    // must survive untouched until ResolveEmbeddedTextures runs.
    MaterialDocument doc{};
    doc.materialName = "KeepTest";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    doc.textures["albedoMap"] = std::string(kEmbeddedTexturePrefix) + "0";
    m_rs->Materials().RegisterMaterialFromDocument(matGuid, doc);

    EXPECT_EQ(mat->GetTexture(albedo), fakeAlbedo)
        << "Slot listed in new doc must NOT be cleared by the sweep";
    EXPECT_EQ(mat->GetBindlessTextureIndex(albedo), 50u);
}

TEST_F(TextureHotReloadPropagationTest, UnregisterMaterialClearsAllRefs)
{
    GUID matGuid = GUID::Generate();
    GUID texA = GUID::Generate();
    GUID texB = GUID::Generate();

    Material* mat = MakeMaterial(matGuid);
    ASSERT_NE(mat, nullptr);

    m_rs->Textures().TrackMaterialTextureRefForTesting(matGuid, "albedoMap"_sid, texA);
    m_rs->Textures().TrackMaterialTextureRefForTesting(matGuid, "normalMap"_sid, texB);
    EXPECT_EQ(m_rs->Textures().CountMaterialsReferencingTextureForTesting(texA), 1u);
    EXPECT_EQ(m_rs->Textures().CountMaterialsReferencingTextureForTesting(texB), 1u);

    // Unregistering the material must drop all its slot refs — otherwise a
    // future eviction would walk a dangling (matGuid, slotName) entry and
    // Find() would return nullptr per Material lookup.
    m_rs->Materials().Registry().Unregister(matGuid);

    EXPECT_EQ(m_rs->Textures().CountMaterialsReferencingTextureForTesting(texA), 0u);
    EXPECT_EQ(m_rs->Textures().CountMaterialsReferencingTextureForTesting(texB), 0u);
}

// ---- Runtime texture override (VideoTextureSystem's binding route) ----
//
// A video texture overrides a material slot with a handle that has no asset
// GUID at all. The override is only reversible because BindMaterialTexture
// writes the GPU side WITHOUT touching the tracked authored ref: that edge is
// the sole record of what the slot is supposed to hold, and
// RestoreMaterialTextureBinding reads it back. If a bind ever cleared or
// rewrote the edge, ending the override would silently make the runtime
// texture the material's new "authored" content.

TEST_F(TextureHotReloadPropagationTest, RuntimeOverrideBindPreservesAuthoredRef)
{
    GUID matGuid = GUID::Generate();
    GUID authoredTex = GUID::Generate();
    StringId slot = "albedoMap"_sid;

    Material* mat = MakeMaterial(matGuid);
    ASSERT_NE(mat, nullptr);
    m_rs->Textures().TrackMaterialTextureRefForTesting(matGuid, slot, authoredTex);

    TextureDesc td{};
    td.width = 1;
    td.height = 1;
    td.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    td.debugName = "RuntimeOverride";
    const TextureHandle overrideTex = m_device->CreateTexture(td);
    ASSERT_TRUE(overrideTex.IsValid());

    m_rs->Textures().BindMaterialTexture(mat, slot, overrideTex);
    EXPECT_EQ(mat->GetTexture(slot), overrideTex);

    // The hinge: the authored edge is untouched, so the override is reversible.
    GUID readBack{};
    EXPECT_TRUE(m_rs->Textures().MaterialTextureRefForTesting(matGuid, slot, readBack));
    EXPECT_EQ(readBack, authoredTex);
    EXPECT_EQ(m_rs->Textures().CountMaterialsReferencingTextureForTesting(authoredTex), 1u);

    m_rs->Textures().DiscardTextureDeferred(overrideTex);
    m_rs->Textures().FlushPendingUploads();
}

TEST_F(TextureHotReloadPropagationTest, RestoreAfterOverrideReturnsSlotToDefault)
{
    GUID matGuid = GUID::Generate();
    StringId slot = "albedoMap"_sid;

    Material* mat = MakeMaterial(matGuid);
    ASSERT_NE(mat, nullptr);
    const uint32_t defaultIdx = mat->GetBindlessTextureIndex(slot);

    TextureDesc td{};
    td.width = 1;
    td.height = 1;
    td.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    td.debugName = "RuntimeOverrideNoAuthored";
    const TextureHandle overrideTex = m_device->CreateTexture(td);
    ASSERT_TRUE(overrideTex.IsValid());

    m_rs->Textures().BindMaterialTexture(mat, slot, overrideTex);
    ASSERT_EQ(mat->GetTexture(slot), overrideTex);
    ASSERT_NE(mat->GetBindlessTextureIndex(slot), defaultIdx);

    // No authored ref for this slot: ending the override must return it to the
    // slot's bindless default, not leave the material sampling a texture that
    // is about to be retired. This is the exact release VideoTextureSystem runs
    // when a video source is cleared or its entity is disabled.
    m_rs->Textures().RestoreMaterialTextureBinding(mat, matGuid, slot);
    EXPECT_FALSE(mat->GetTexture(slot).IsValid());
    EXPECT_EQ(mat->GetBindlessTextureIndex(slot), defaultIdx);

    m_rs->Textures().DiscardTextureDeferred(overrideTex);
    m_rs->Textures().FlushPendingUploads();
}

// Publish-gate (option c): a record-worker variant miss must NOT compile inline — a
// cold shaderc variant is 10+s and would stall the record thread / scene-build pump.
// It enqueues an async compile (deduped) and skips the draw; MaterialSystem::BeginFrame
// drains the queue and submits the compiles to the prewarm workers (inline when the
// job system is down, as here). This locks the determinism seam: miss -> enqueue
// (deduped) -> drain -> the variant is warm and the draw self-heals. The zero-record-
// thread-compiles property is runtime-verified in the editor on a cold load.
TEST_F(MaterialPipelineCompilationTest, PublishGate_VariantMissEnqueuesAsync_DrainWarmsCache)
{
    MaterialDocument doc{};
    doc.materialName = "PublishGatePBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid())
        << "base pipeline must be published before a variant can be compiled";
    const Material* other = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(other, nullptr);

    auto& variants = m_rs->Materials().Variants();

    // A vertex-flags combo the guessed prewarm enumeration does not cover (adds
    // vertex color) -> a genuine cold variant key the record path would previously
    // have self-heal-compiled inline on the record thread.
    const VertexAttributeFlags vf = VertexAttributeFlags::StandardMesh
        | VertexAttributeFlags::HasColor;
    const MaterialKeyword passKw = MaterialKeyword::ForwardPlus
        | MaterialKeyword::Instanced | MaterialKeyword::Shadows;

    // Miss -> enqueue + skip. The variant is NOT compiled inline.
    const auto key = variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, passKw, /*sampleCount=*/1u,
        FrontFace::CounterClockwise, ColorDepthTest::Material);
    EXPECT_FALSE(variants.HasColorVariantForTesting(key))
        << "a missed variant must not be compiled inline on the record path";
    EXPECT_EQ(variants.PendingVariantCompileCount(), 1u);
    EXPECT_TRUE(variants.HasPipelineBuildsInFlight(*mat)) << "a queued miss is in flight";
    EXPECT_FALSE(variants.HasPipelineBuildsInFlight(*other))
        << "another material's draws are not waiting on this compile";

    // Re-request the same key -> deduped (still one pending, still not compiled).
    variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, passKw, 1u,
        FrontFace::CounterClockwise, ColorDepthTest::Material);
    EXPECT_EQ(variants.PendingVariantCompileCount(), 1u)
        << "an in-flight variant compile must not be requested twice";

    const uint64_t before = variants.AsyncVariantCompileCount();

    // Drain: with the engine job system down (headless) the compile runs inline.
    variants.SubmitPendingVariantCompiles();

    EXPECT_EQ(variants.PendingVariantCompileCount(), 0u) << "drain must consume the queue";
    EXPECT_FALSE(variants.HasColorVariantForTesting(key))
        << "the compiled unit is queued for the serial apply — the compile path "
           "must not write the live cache node";
    EXPECT_EQ(variants.AsyncVariantCompileCount(), before + 1u)
        << "exactly one variant compile ran for the deduped request";
    EXPECT_TRUE(variants.HasPipelineBuildsInFlight(*mat))
        << "a compiled variant stays in flight until the serial apply publishes it — "
           "draws still skip it, so render-once consumers must keep waiting";

    variants.ApplyPendingVariantPublishes();
    EXPECT_TRUE(variants.HasColorVariantForTesting(key))
        << "the serial apply must warm the variant cache so the draw self-heals";
    EXPECT_FALSE(variants.HasPipelineBuildsInFlight(*mat)) << "the publish ends the in-flight window";
}

namespace
{
MaterialDocument SharedVariantDocument()
{
    MaterialDocument doc{};
    doc.materialName = "SharedVariantPBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    return doc;
}

// The pass of a color miss. The defaults are the pass that the publish tests share.
struct SharedVariantPass
{
    VertexAttributeFlags VertexFlags = VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor;
    PrimitiveTopology Topology = PrimitiveTopology::TriangleList;
    MaterialKeyword PassKeywords = MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows;
    FrontFace Winding = FrontFace::CounterClockwise;
    ColorDepthTest DepthTest = ColorDepthTest::Material;
};

// A color miss of `material` on `pass`.
PipelineVariantCache::InstancedVariantKey MissSharedVariant(PipelineVariantCache& variants, const Material& material,
                                                            const SharedVariantPass& pass = {})
{
    return variants.EnqueueColorVariantCompileForTesting(material, pass.VertexFlags, pass.Topology, pass.PassKeywords,
                                                         1u, pass.Winding, pass.DepthTest);
}

// Compiles and publishes the color variant of `material` that MissSharedVariant asks for.
PipelineVariantCache::InstancedVariantKey PublishSharedVariant(PipelineVariantCache& variants, const Material& material)
{
    const auto key = MissSharedVariant(variants, material);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    return key;
}

// The part of the color variant inputs that a row of ColorVariantInputRows changes.
enum class ColorVariantInput
{
    CacheKey,     // the material's compile cache key: its variant key or its shader source
    BasePipeline, // the material's base pipeline (its fixed-function state), with an equal compile cache key
    Pass,         // the color key of the miss
};

// SharedVariantDocument with alpha blending.
MaterialDocument BlendedSharedVariantDocument()
{
    MaterialDocument doc = SharedVariantDocument();
    doc.alphaMode = MaterialAlphaMode::Blend;
    return doc;
}

// A material document and a pass that differ in one input from a published variant: the variant of
// SharedVariantDocument, or of BlendedSharedVariantDocument when AgainstBlended is set, on the default pass.
struct ColorVariantInputRow
{
    const char* Name = "";
    ColorVariantInput Changes = ColorVariantInput::Pass;
    MaterialDocument Document = SharedVariantDocument();
    SharedVariantPass Pass{};
    bool AgainstBlended = false;
};

// One row for each input that RunColorVariantCompile builds a color variant from.
std::vector<ColorVariantInputRow> ColorVariantInputRows()
{
    std::vector<ColorVariantInputRow> rows;
    const auto add = [&rows](const char* name, ColorVariantInput changes) -> ColorVariantInputRow&
    { return rows.emplace_back(ColorVariantInputRow{name, changes}); };
    add("user keyword", ColorVariantInput::CacheKey).Document.keywords = {"SHARED_VARIANT_TEST"};
    add("surface shader", ColorVariantInput::CacheKey).Document.surfaceShader = "Surfaces/unlit_solid.glsl";
    add("double-sided", ColorVariantInput::BasePipeline).Document.doubleSided = true;
    add("depth test off", ColorVariantInput::BasePipeline).Document.zTest = false;
    add("depth write off", ColorVariantInput::BasePipeline).Document.zWrite = false;
    ColorVariantInputRow& blend = add("blend equation", ColorVariantInput::BasePipeline);
    blend.AgainstBlended = true;
    blend.Document = BlendedSharedVariantDocument();
    // The alpha equation only: the color equation sets the blend keywords of the compile cache key.
    blend.Document.blend = MaterialBlendState{.DstAlphaFactor = MaterialBlendFactor::One};
    add("vertex flags", ColorVariantInput::Pass).Pass.VertexFlags = VertexAttributeFlags::StandardMesh;
    add("pass keywords", ColorVariantInput::Pass).Pass.PassKeywords =
        MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced;
    add("topology", ColorVariantInput::Pass).Pass.Topology = PrimitiveTopology::TriangleStrip;
    add("winding", ColorVariantInput::Pass).Pass.Winding = FrontFace::Clockwise;
    add("depth test of the pass", ColorVariantInput::Pass).Pass.DepthTest = ColorDepthTest::EqualToPrepass;
    return rows;
}
} // namespace

// A material whose variant inputs equal a published variant's uses that variant in the miss call:
// it compiles nothing and does not wait a frame.
TEST_F(MaterialPipelineCompilationTest, AMissWithTheInputsOfAPublishedVariantUsesItInTheSameCall)
{
    Material* first = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), SharedVariantDocument());
    const Material* second = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), SharedVariantDocument());
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_EQ(first->GetGraphicsPipelineId(), second->GetGraphicsPipelineId());
    auto& variants = m_rs->Materials().Variants();
    const auto firstKey = PublishSharedVariant(variants, *first);
    ASSERT_TRUE(variants.HasColorVariantForTesting(firstKey));

    const auto secondKey = MissSharedVariant(variants, *second);
    ASSERT_TRUE(variants.HasColorVariantForTesting(secondKey)) << "the miss did not use the published variant";
    const auto adopted = variants.SnapshotColorVariantForTesting(secondKey);
    EXPECT_EQ(adopted.CurrentPipelineId, variants.SnapshotColorVariantForTesting(firstKey).CurrentPipelineId);
    EXPECT_EQ(adopted.MaterialVersion, second->GetVersion());
    EXPECT_EQ(variants.PendingVariantCompileCount(), 0u);
}

// The capture pass exposes the complete unit that a draw binds. Each material publishes its own
// version and waits for its own pass, even when both use the same compiled unit.
TEST_F(MaterialPipelineCompilationTest, SceneWarmPublishesAnEqualColorUnitOncePerMaterialWithOneCompile)
{
    auto& materials = m_rs->Materials();
    auto& variants = materials.Variants();
    const MaterialDocument doc = SharedVariantDocument();
    const Material* first = materials.RegisterMaterialFromDocument(GUID::Generate(), doc);
    const Material* second = materials.RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    materials.RecompileMaterialPipeline(second->GetGuid(), doc);
    ASSERT_NE(first->GetVersion(), second->GetVersion());
    ASSERT_TRUE(first->GetGraphicsPipelineId().IsValid());
    ASSERT_EQ(first->GetGraphicsPipelineId(), second->GetGraphicsPipelineId());

    HeldPipelineBuilds held(*m_device);
    const SharedVariantPass pass{.PassKeywords = MaterialKeyword::SurfaceCapture};
    const PipelineFormatKey formats = FarCaptureFormatKey();
    const uint64_t before = variants.AsyncVariantCompileCount();
    std::vector<GUID> published;
    EventSubscription subscription = variants.VariantPublished.Subscribe(
        [&published](const GUID& guid) { published.push_back(guid); });
    for (const Material* material : {first, second})
    {
        variants.WarmColorVariant(*material, pass.VertexFlags, pass.Topology, pass.PassKeywords, pass.Winding,
                                  pass.DepthTest, formats);
        ASSERT_EQ(variants.PendingVariantCompileCount(), 1u);
        variants.SubmitPendingVariantCompiles();
        EXPECT_TRUE(published.empty());
        EXPECT_TRUE(variants.HasPipelineBuildsInFlight(*material));
        variants.ApplyPendingVariantPublishes();
        ASSERT_EQ(published.size(), 1u);
        EXPECT_EQ(published.front(), material->GetGuid());
        published.clear();
        EXPECT_EQ(variants.AsyncVariantCompileCount(), before + 1u);
        EXPECT_TRUE(variants.HasPipelineBuildsInFlight(*material)) << "the pass build is still held";
    }

    const auto* source = variants.FindOrRequestCaptureVariant(*first, pass.VertexFlags, pass.Topology, pass.Winding);
    const auto* reused = variants.FindOrRequestCaptureVariant(*second, pass.VertexFlags, pass.Topology, pass.Winding);
    ASSERT_NE(source, nullptr);
    ASSERT_NE(reused, nullptr);
    ASSERT_NE(source->VariantMeta, nullptr);
    ASSERT_FALSE(source->SetLayouts.empty());
    EXPECT_EQ(reused->PipelineId, source->PipelineId);
    EXPECT_EQ(reused->SetLayouts, source->SetLayouts);
    EXPECT_EQ(reused->VariantMeta, source->VariantMeta);
    EXPECT_EQ(reused->MaterialVersion, second->GetVersion());
    ASSERT_EQ(held.Jobs.size(), 1u);
    held.RunAll();
    EXPECT_FALSE(variants.HasPipelineBuildsInFlight(*second));
}

// A base recompile advances the compile epoch but keeps the pass shader cached. After a fresh
// publication an older entry still needs its own refresh.
TEST_F(MaterialPipelineCompilationTest, ColorWorkerCompilesDifferentBasesNewEpochsAndStaleEntries)
{
    auto& materials = m_rs->Materials();
    auto& variants = materials.Variants();
    const MaterialDocument doc = SharedVariantDocument();
    MaterialDocument changed = doc;
    changed.zTest = false;
    const Material* first = materials.RegisterMaterialFromDocument(GUID::Generate(), doc);
    const Material* other = materials.RegisterMaterialFromDocument(GUID::Generate(), changed);
    const Material* fresh = materials.RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(other, nullptr);
    ASSERT_NE(fresh, nullptr);
    ASSERT_EQ(first->GetVariantKey(), other->GetVariantKey());
    ASSERT_NE(first->GetGraphicsPipelineId(), other->GetGraphicsPipelineId());
    const uint64_t before = variants.AsyncVariantCompileCount();
    const auto firstKey = PublishSharedVariant(variants, *first);
    const auto otherKey = PublishSharedVariant(variants, *other);
    ASSERT_TRUE(variants.HasColorVariantForTesting(firstKey));
    ASSERT_TRUE(variants.HasColorVariantForTesting(otherKey));
    EXPECT_EQ(variants.AsyncVariantCompileCount(), before + 2u);

    materials.RecompileMaterialPipeline(first->GetGuid(), doc);
    ASSERT_EQ(first->GetGraphicsPipelineId(), fresh->GetGraphicsPipelineId());
    ASSERT_NE(variants.SnapshotColorVariantForTesting(firstKey).MaterialVersion, first->GetVersion());
    const auto freshKey = PublishSharedVariant(variants, *fresh);
    ASSERT_TRUE(variants.HasColorVariantForTesting(freshKey));
    EXPECT_EQ(variants.AsyncVariantCompileCount(), before + 3u);

    const SharedVariantPass pass{};
    PipelineFormatKey formats{};
    formats.ColorCount = 1;
    formats.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    formats.DepthFormat = TextureFormat::D32_FLOAT;
    variants.WarmColorVariant(*first, pass.VertexFlags, pass.Topology, pass.PassKeywords, pass.Winding,
                              pass.DepthTest, formats);
    ASSERT_EQ(variants.PendingVariantCompileCount(), 1u);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    EXPECT_EQ(variants.AsyncVariantCompileCount(), before + 4u);
    EXPECT_EQ(variants.SnapshotColorVariantForTesting(firstKey).MaterialVersion, first->GetVersion());
}

// A miss uses a published variant only when every input of its compile is equal. Each row changes one input
// against the published variant: the compile cache key, the base pipeline, or the color key of the miss. Each
// miss queues a compile and gets no variant.
TEST_F(MaterialPipelineCompilationTest, AMissThatDiffersInOneInputOfTheCompileQueuesACompileAndGetsNoVariant)
{
    auto& materials = m_rs->Materials();
    auto& variants = materials.Variants();
    const Material* published = materials.RegisterMaterialFromDocument(GUID::Generate(), SharedVariantDocument());
    const Material* blended =
        materials.RegisterMaterialFromDocument(GUID::Generate(), BlendedSharedVariantDocument());
    const Material* twin = materials.RegisterMaterialFromDocument(GUID::Generate(), SharedVariantDocument());
    ASSERT_NE(published, nullptr);
    ASSERT_NE(blended, nullptr);
    ASSERT_NE(twin, nullptr);
    PublishSharedVariant(variants, *published);
    PublishSharedVariant(variants, *blended);
    ASSERT_TRUE(variants.HasColorVariantForTesting(MissSharedVariant(variants, *twin)))
        << "positive control: a miss with equal inputs uses the published variant";

    for (const ColorVariantInputRow& row : ColorVariantInputRows())
    {
        SCOPED_TRACE(row.Name);
        const Material* material = twin;
        if (row.Changes != ColorVariantInput::Pass)
        {
            const Material* source = row.AgainstBlended ? blended : published;
            material = materials.RegisterMaterialFromDocument(GUID::Generate(), row.Document);
            ASSERT_NE(material, nullptr);
            ASSERT_TRUE(material->GetGraphicsPipelineId().IsValid());
            const bool sameCacheKey =
                material->GetVariantKey() == source->GetVariantKey() &&
                material->GetCompileSpec().surfaceShaderPath == source->GetCompileSpec().surfaceShaderPath;
            ASSERT_EQ(sameCacheKey, row.Changes == ColorVariantInput::BasePipeline);
            if (row.Changes == ColorVariantInput::BasePipeline)
                ASSERT_NE(material->GetGraphicsPipelineId(), source->GetGraphicsPipelineId());
        }
        const size_t queued = variants.PendingVariantCompileCount();
        const auto key = MissSharedVariant(variants, *material, row.Pass);
        EXPECT_FALSE(variants.HasColorVariantForTesting(key)) << "the miss used a variant of other inputs";
        EXPECT_EQ(variants.PendingVariantCompileCount(), queued + 1u);
    }
}

// A shader edit that lands while a compile runs: the compile serves its own material, and publishes no variant
// for other materials. A later miss with the same inputs compiles again.
TEST_F(MaterialPipelineCompilationTest, ACompileThatAShaderEditOvertakesPublishesNoVariant)
{
    auto& materials = m_rs->Materials();
    auto& variants = materials.Variants();
    const Material* first = materials.RegisterMaterialFromDocument(GUID::Generate(), SharedVariantDocument());
    ASSERT_NE(first, nullptr);
    const auto firstKey = MissSharedVariant(variants, *first);
    variants.SubmitPendingVariantCompiles();
    materials.NotifyShaderSourceEdited(m_shaderDir / "Surfaces/standard_pbr.glsl");
    materials.DrainPendingShaderSourceEdits();
    variants.ApplyPendingVariantPublishes();
    ASSERT_TRUE(variants.HasColorVariantForTesting(firstKey)) << "positive control: the compile reached the apply";

    const Material* second = materials.RegisterMaterialFromDocument(GUID::Generate(), SharedVariantDocument());
    ASSERT_NE(second, nullptr);
    const auto secondKey = MissSharedVariant(variants, *second);
    EXPECT_FALSE(variants.HasColorVariantForTesting(secondKey)) << "a miss used a variant compiled before the edit";
    EXPECT_EQ(variants.PendingVariantCompileCount(), 1u);
}

// A shader edit retires the published variants: an adopted entry stops serving as current, and a later miss with
// the same inputs compiles again.
TEST_F(MaterialPipelineCompilationTest, AShaderEditRetiresAnAdoptedVariantAndItsSource)
{
    const Material* first = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), SharedVariantDocument());
    const Material* second = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), SharedVariantDocument());
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    auto& variants = m_rs->Materials().Variants();
    PublishSharedVariant(variants, *first);
    const auto secondKey = MissSharedVariant(variants, *second);
    ASSERT_TRUE(variants.HasColorVariantForTesting(secondKey)) << "the miss did not use the published variant";

    m_rs->Materials().NotifyShaderSourceEdited(m_shaderDir / "Surfaces/standard_pbr.glsl");
    m_rs->Materials().DrainPendingShaderSourceEdits();
    EXPECT_NE(variants.SnapshotColorVariantForTesting(secondKey).MaterialVersion, second->GetVersion())
        << "the adopted entry still serves as current after the edit";

    const Material* third = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), SharedVariantDocument());
    ASSERT_NE(third, nullptr);
    ASSERT_EQ(third->GetGraphicsPipelineId(), first->GetGraphicsPipelineId());
    const auto thirdKey = MissSharedVariant(variants, *third);
    EXPECT_FALSE(variants.HasColorVariantForTesting(thirdKey)) << "a miss used a variant compiled before the edit";
    EXPECT_EQ(variants.PendingVariantCompileCount(), 1u);
}

namespace
{
// The sky light's twins: a sphere's views draw their IBL colour passes with SkyLightSphere or without it.
constexpr PipelineVariantCache::TwinRule kSkyLightTwinRule{MaterialKeyword::SkyLightSphere, MaterialKeyword::IBL,
                                                           MaterialKeyword::SkyLightFlatHeight};
constexpr MaterialKeyword kTwinPass =
    MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows | MaterialKeyword::IBL;

PipelineVariantCache::InstancedVariantKey WithSkyLightSphere(PipelineVariantCache::InstancedVariantKey key)
{
    key.PassKeywords |= MaterialKeyword::SkyLightSphere;
    return key;
}
} // namespace

// A variant built while no twin rule held (a flat scene before a planet scene, the frames before the sky light's
// table lands) gets its twin at the first serial frame begin under the rule, with no draw. A flat planet's key and
// a key without IBL get none.
TEST_F(MaterialPipelineCompilationTest, TwinsOfVariantsBuiltBeforeATwinRuleCompileWhenTheRuleIsSet)
{
    MaterialDocument doc{};
    doc.materialName = "TwinRulePBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    auto& variants = m_rs->Materials().Variants();
    const auto compile = [&variants, mat](MaterialKeyword pass)
    {
        constexpr VertexAttributeFlags vf = VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor;
        return variants.EnqueueColorVariantCompileForTesting(*mat, vf, PrimitiveTopology::TriangleList, pass, 1u,
                                                             FrontFace::CounterClockwise, ColorDepthTest::Material);
    };
    const auto plain = compile(kTwinPass);
    const auto flat = compile(kTwinPass | MaterialKeyword::SkyLightFlatHeight);
    const auto withoutIbl = compile(kTwinPass & ~MaterialKeyword::IBL);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    ASSERT_TRUE(variants.HasColorVariantForTesting(plain));
    ASSERT_FALSE(variants.HasColorVariantForTesting(WithSkyLightSphere(plain))) << "a twin compiled with no rule";

    variants.SetTwinRule(kSkyLightTwinRule);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    EXPECT_TRUE(variants.HasColorVariantForTesting(WithSkyLightSphere(plain)))
        << "the twin of a variant built before the rule waits for a draw";
    EXPECT_FALSE(variants.HasColorVariantForTesting(WithSkyLightSphere(flat))) << "a flat planet's key has a twin";
    EXPECT_FALSE(variants.HasColorVariantForTesting(WithSkyLightSphere(withoutIbl))) << "a key without IBL has a twin";
}

// While a twin rule holds, a colour compile that a draw queued submits its twin with it, in the same serial
// frame begin, so the frame a view switches compiles nothing.
TEST_F(MaterialPipelineCompilationTest, ACompileQueuedUnderATwinRuleSubmitsItsTwinWithIt)
{
    MaterialDocument doc{};
    doc.materialName = "TwinQueuePBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    auto& variants = m_rs->Materials().Variants();
    variants.SetTwinRule(kSkyLightTwinRule);
    variants.SubmitPendingVariantCompiles();
    const auto plain = variants.EnqueueColorVariantCompileForTesting(
        *mat, VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor, PrimitiveTopology::TriangleList,
        kTwinPass, 1u, FrontFace::CounterClockwise, ColorDepthTest::Material);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    EXPECT_TRUE(variants.HasColorVariantForTesting(plain));
    EXPECT_TRUE(variants.HasColorVariantForTesting(WithSkyLightSphere(plain)))
        << "the twin of a queued compile waits for another frame";
}

// A twin rule set after a variant was built for a pass format builds the twin's pipeline for that format at the
// serial frame begin, so the first frame a view switches finds the twin's pipeline warm.
TEST_F(MaterialPipelineCompilationTest, ATwinRuleBuildsTheTwinsPipelineForEachPassFormatItsVariantWasBuiltFor)
{
    MaterialDocument doc{};
    doc.materialName = "TwinFormatPBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    auto& variants = m_rs->Materials().Variants();
    PipelineFormatKey fk{};
    fk.ColorCount = 1;
    fk.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    fk.DepthFormat = TextureFormat::D32_FLOAT;
    const VertexAttributeFlags vf = VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor;
    variants.WarmColorVariant(*mat, vf, PrimitiveTopology::TriangleList, kTwinPass, FrontFace::CounterClockwise,
                              ColorDepthTest::Material, fk);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    variants.PruneSettledConcreteWarmWaits();
    const auto plain = variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, kTwinPass, fk.RasterizationSamples, FrontFace::CounterClockwise,
        ColorDepthTest::Material);
    ASSERT_TRUE(variants.HasColorVariantForTesting(plain));
    ASSERT_FALSE(variants.HasColorVariantForTesting(WithSkyLightSphere(plain))) << "a twin compiled with no rule";

    variants.SetTwinRule(kSkyLightTwinRule);
    for (int frame = 0; frame < 2; ++frame)
    {
        variants.SubmitPendingVariantCompiles();
        variants.ApplyPendingVariantPublishes();
        variants.PruneSettledConcreteWarmWaits();
    }
    ASSERT_TRUE(variants.HasColorVariantForTesting(WithSkyLightSphere(plain))) << "the rule compiled no twin";
    const GraphicsPipelineId twin = variants.SnapshotColorVariantForTesting(WithSkyLightSphere(plain)).CurrentPipelineId;
    ASSERT_TRUE(twin.IsValid());
    EXPECT_TRUE(m_device->TryGetWarmGraphicsPipeline(twin, fk).IsValid())
        << "the twin's pipeline is not built for the pass format its variant was built for";
}

// An Equal key and a Material key that differ in nothing else keep their own pass formats: the twin rule builds
// each twin's pipeline only for the formats its own key was built for.
TEST_F(MaterialPipelineCompilationTest, AnEqualKeyAndAMaterialKeyKeepTheirOwnPassFormatsForTheTwinRule)
{
    MaterialDocument doc{};
    doc.materialName = "TwinDepthTestPBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    auto& variants = m_rs->Materials().Variants();
    PipelineFormatKey materialFormats{};
    materialFormats.ColorCount = 1;
    materialFormats.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    materialFormats.DepthFormat = TextureFormat::D32_FLOAT;
    PipelineFormatKey equalFormats = materialFormats;
    equalFormats.ColorFormats[0] = TextureFormat::RGBA8_UNORM;
    const VertexAttributeFlags vf = VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor;
    variants.WarmColorVariant(*mat, vf, PrimitiveTopology::TriangleList, kTwinPass, FrontFace::CounterClockwise,
                              ColorDepthTest::Material, materialFormats);
    variants.WarmColorVariant(*mat, vf, PrimitiveTopology::TriangleList, kTwinPass, FrontFace::CounterClockwise,
                              ColorDepthTest::EqualToPrepass, equalFormats);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    variants.PruneSettledConcreteWarmWaits();
    const auto plain = variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, kTwinPass, 1u, FrontFace::CounterClockwise, ColorDepthTest::Material);
    const auto equal = variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, kTwinPass, 1u, FrontFace::CounterClockwise,
        ColorDepthTest::EqualToPrepass);
    ASSERT_TRUE(variants.HasColorVariantForTesting(plain));
    ASSERT_TRUE(variants.HasColorVariantForTesting(equal));

    variants.SetTwinRule(kSkyLightTwinRule);
    for (int frame = 0; frame < 2; ++frame)
    {
        variants.SubmitPendingVariantCompiles();
        variants.ApplyPendingVariantPublishes();
        variants.PruneSettledConcreteWarmWaits();
    }
    ASSERT_TRUE(variants.HasColorVariantForTesting(WithSkyLightSphere(plain)));
    ASSERT_TRUE(variants.HasColorVariantForTesting(WithSkyLightSphere(equal)));
    const GraphicsPipelineId plainTwin =
        variants.SnapshotColorVariantForTesting(WithSkyLightSphere(plain)).CurrentPipelineId;
    const GraphicsPipelineId equalTwin =
        variants.SnapshotColorVariantForTesting(WithSkyLightSphere(equal)).CurrentPipelineId;
    ASSERT_TRUE(plainTwin.IsValid());
    ASSERT_TRUE(equalTwin.IsValid());
    ASSERT_NE(plainTwin, equalTwin);
    EXPECT_TRUE(m_device->TryGetWarmGraphicsPipeline(plainTwin, materialFormats).IsValid());
    EXPECT_TRUE(m_device->TryGetWarmGraphicsPipeline(equalTwin, equalFormats).IsValid());
    EXPECT_FALSE(m_device->TryGetWarmGraphicsPipeline(plainTwin, equalFormats).IsValid())
        << "the Material twin was built for the Equal key's pass format";
    EXPECT_FALSE(m_device->TryGetWarmGraphicsPipeline(equalTwin, materialFormats).IsValid())
        << "the Equal twin was built for the Material key's pass format";
}

// A draw that asks for its colour variant's pipeline under a twin rule hands its pass format to the twin: the next
// prune requests the twin's pipeline for that format.
TEST_F(MaterialPipelineCompilationTest, ADrawsPipelineBuildUnderATwinRuleBuildsTheTwinsPipelineForItsPassFormat)
{
    MaterialDocument doc{};
    doc.materialName = "TwinDrawPBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    auto& variants = m_rs->Materials().Variants();
    PipelineFormatKey fk{};
    fk.ColorCount = 1;
    fk.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    fk.DepthFormat = TextureFormat::D32_FLOAT;
    variants.SetTwinRule(kSkyLightTwinRule);
    variants.SubmitPendingVariantCompiles();
    const auto plain = variants.EnqueueColorVariantCompileForTesting(
        *mat, VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor, PrimitiveTopology::TriangleList,
        kTwinPass, fk.RasterizationSamples, FrontFace::CounterClockwise, ColorDepthTest::Material);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    ASSERT_TRUE(variants.HasColorVariantForTesting(WithSkyLightSphere(plain)));
    const GraphicsPipelineId twin = variants.SnapshotColorVariantForTesting(WithSkyLightSphere(plain)).CurrentPipelineId;
    ASSERT_FALSE(m_device->TryGetWarmGraphicsPipeline(twin, fk).IsValid()) << "the twin's pipeline started warm";

    HeldPipelineBuilds held(*m_device);
    variants.RequestColorBuildForTesting(plain, fk);
    variants.PruneSettledConcreteWarmWaits();
    held.RunAll();
    EXPECT_TRUE(m_device->TryGetWarmGraphicsPipeline(twin, fk).IsValid())
        << "the draw's pass format did not reach the twin's pipeline";
}

// A draw that finds a backend pipeline cold records its material as waiting on
// the device's build (EnsureConcreteWarm). Render-once consumers (model
// thumbnails) poll HasPipelineBuildsInFlight and must not render inside that
// window. Once the build settles, Warm or Failed, the material no longer waits
// and nothing is queued again; the per-frame prune then forgets the wait, so a
// later pipeline cache clear (a device rebuild) does not request a pipeline no draw uses.
TEST_F(MaterialPipelineCompilationTest, ConcreteWarm_MaterialWaitsWhileItsBackendBuildIsPending)
{
    MaterialDocument doc{};
    doc.materialName = "ConcreteWarmPBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    const GraphicsPipelineId id = mat->GetGraphicsPipelineId();
    ASSERT_TRUE(id.IsValid()) << "base pipeline must be published before its concrete build is asked for";
    const Material* other = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(other, nullptr);

    auto& variants = m_rs->Materials().Variants();
    HeldPipelineBuilds held(*m_device);
    PipelineFormatKey fk{};
    fk.ColorCount = 1;
    fk.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    fk.DepthFormat = TextureFormat::D32_FLOAT;
    ASSERT_FALSE(m_device->TryGetWarmGraphicsPipeline(id, fk).IsValid()) << "the pass format must start cold";
    ASSERT_FALSE(variants.HasPipelineBuildsInFlight(*mat));

    EXPECT_FALSE(variants.EnsureConcreteWarm(*mat, id, fk)) << "the build ran on the declaring thread";
    ASSERT_EQ(held.Jobs.size(), 1u);
    EXPECT_TRUE(variants.HasPipelineBuildsInFlight(*mat)) << "a material whose pipeline is building does not wait";
    EXPECT_FALSE(variants.HasPipelineBuildsInFlight(*other)) << "another material's draws are not waiting on this build";
    variants.PruneSettledConcreteWarmWaits();
    EXPECT_TRUE(variants.HasPipelineBuildsInFlight(*mat)) << "the prune dropped a wait whose build is still pending";

    const uint64_t beforeLanding = m_rs->Materials().PipelineReadinessEpoch();
    held.RunAll();
    EXPECT_FALSE(variants.HasPipelineBuildsInFlight(*mat)) << "the landed build kept the material waiting";
    variants.PruneSettledConcreteWarmWaits();
    const uint64_t afterLanding = m_rs->Materials().PipelineReadinessEpoch();
    EXPECT_GT(afterLanding, beforeLanding) << "a cold pipeline that turned warm makes its skipped draws drawable";
    EXPECT_TRUE(variants.EnsureConcreteWarm(*mat, id, fk));

    // An id with no interned desc: its build fails, once.
    const GraphicsPipelineId neverInterned{std::numeric_limits<uint32_t>::max()};
    EXPECT_FALSE(variants.EnsureConcreteWarm(*mat, neverInterned, fk));
    EXPECT_TRUE(variants.HasPipelineBuildsInFlight(*mat));
    FastHashSet<GUID> awaiting{mat->GetGuid()};
    variants.RetainMaterialsWithBuildsInFlight(awaiting);
    EXPECT_TRUE(awaiting.contains(mat->GetGuid()));
    held.RunAll();
    variants.RetainMaterialsWithBuildsInFlight(awaiting);
    EXPECT_TRUE(awaiting.empty()) << "a failed build kept the scene waiting";
    EXPECT_FALSE(variants.HasPipelineBuildsInFlight(*mat)) << "a failed build kept the material waiting";
    EXPECT_FALSE(variants.EnsureConcreteWarm(*mat, neverInterned, fk));
    EXPECT_TRUE(held.Jobs.empty()) << "a failed build was queued again";
    variants.PruneSettledConcreteWarmWaits();
    EXPECT_EQ(m_rs->Materials().PipelineReadinessEpoch(), afterLanding) << "a failed build makes nothing drawable";

    variants.PruneSettledConcreteWarmWaits();
    m_device->GetMutablePipelineCache().ClearConcreteOnly();
    EXPECT_FALSE(variants.HasPipelineBuildsInFlight(*mat)) << "a settled wait outlived the prune";
    EXPECT_TRUE(held.Jobs.empty()) << "the invalidation re-requested a pipeline no draw uses";
}

TEST_F(MaterialPipelineCompilationTest, ScenePollFollowsQueuedVariantsAndSharedBuildsUntilTheySettle)
{
    auto& materials = m_rs->Materials();
    auto& variants = materials.Variants();
    const auto doc = SharedVariantDocument();
    const GUID color = GUID::Generate();
    const GUID depth = GUID::Generate();
    const GUID concrete = GUID::Generate();
    const GUID removed = GUID::Generate();
    const Material* colorMaterial = materials.RegisterMaterialFromDocument(color, doc);
    const Material* depthMaterial = materials.RegisterMaterialFromDocument(depth, doc);
    const Material* concreteMaterial = materials.RegisterMaterialFromDocument(concrete, doc);
    const Material* removedMaterial = materials.RegisterMaterialFromDocument(removed, doc);
    ASSERT_NE(colorMaterial, nullptr);
    ASSERT_NE(depthMaterial, nullptr);
    ASSERT_NE(concreteMaterial, nullptr);
    ASSERT_NE(removedMaterial, nullptr);

    HeldPipelineBuilds held(*m_device);
    PipelineFormatKey formats{};
    formats.ColorCount = 1;
    formats.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    formats.DepthFormat = TextureFormat::D32_FLOAT;
    const GraphicsPipelineId id = colorMaterial->GetGraphicsPipelineId();
    ASSERT_TRUE(id.IsValid());
    for (const Material* owner : {colorMaterial, concreteMaterial, removedMaterial})
        ASSERT_FALSE(variants.EnsureConcreteWarm(*owner, id, formats));
    ASSERT_EQ(held.Jobs.size(), 1u);
    held.Jobs.clear();
    materials.Registry().Unregister(removed);

    MissSharedVariant(variants, *colorMaterial);
    variants.EnqueueDepthVariantCompileForTesting(*depthMaterial, SharedVariantPass{}.VertexFlags,
                                                  PrimitiveTopology::TriangleList, MaterialKeyword::Instanced,
                                                  1u, false, false, FrontFace::CounterClockwise);
    FastHashSet<GUID> awaiting{color, depth, removed};
    // The first poll omits the concrete owner. Asking about it would restart the dropped build.
    const auto poll = [&](bool includeConcrete) {
        variants.RetainMaterialsWithBuildsInFlight(awaiting);
        EXPECT_EQ(awaiting.contains(color), variants.HasPipelineBuildsInFlight(*colorMaterial));
        EXPECT_EQ(awaiting.contains(depth), variants.HasPipelineBuildsInFlight(*depthMaterial));
        if (includeConcrete)
            EXPECT_EQ(awaiting.contains(concrete), variants.HasPipelineBuildsInFlight(*concreteMaterial));
    };
    poll(false);
    EXPECT_EQ(awaiting.size(), 2u);
    EXPECT_TRUE(awaiting.contains(color));
    EXPECT_TRUE(awaiting.contains(depth));
    EXPECT_TRUE(held.Jobs.empty()) << "the only awaited owner of the dropped build still has a compile";

    awaiting.insert(concrete);
    poll(true);
    EXPECT_TRUE(awaiting.contains(concrete));
    ASSERT_EQ(held.RunAll(), 1u);
    variants.SubmitPendingVariantCompiles();
    poll(true);
    EXPECT_EQ(awaiting.size(), 2u) << "the concrete build landed but both variants still await publication";
    EXPECT_FALSE(awaiting.contains(concrete));
    variants.ApplyPendingVariantPublishes();
    poll(true);
    EXPECT_TRUE(awaiting.empty());
}

TEST_F(MaterialPipelineCompilationTest, SceneWarmReasksDroppedBuildsAndPollsTheWaitingDrawsWithoutAllocating)
{
    auto& views = m_rs->Views();
    const auto view = views.AllocateView("Warm", views.AllocateCamera("Warm"));
    auto& pass = views.PerView(view);
    pass.DeclaredWorldPassKeywords = MaterialKeyword::ForwardPlus;
    pass.WorldColorFormatKey.ColorCount = 1;
    pass.WorldColorFormatKey.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    pass.WorldColorFormatKey.DepthFormat = TextureFormat::D32_FLOAT;
    Mesh mesh{};
    mesh.Vertices.resize(3);
    mesh.Vertices[1].Position[0] = 1.0f;
    mesh.Vertices[2].Position[1] = 1.0f;
    mesh.Indices = {0, 1, 2};
    const auto handle = m_rs->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);
    ASSERT_TRUE(handle.IsValid());

    auto& materials = m_rs->Materials();
    auto& warm = materials.SceneWarm();
    const auto doc = SharedVariantDocument();
    constexpr size_t kDraws = 8;
    for (size_t i = 0; i < kDraws; ++i)
    {
        const GUID guid = GUID::Generate();
        ASSERT_NE(materials.RegisterMaterialFromDocument(guid, doc), nullptr);
        warm.Note(handle, guid);
    }

    HeldPipelineBuilds held(*m_device);
    ASSERT_EQ(warm.Step(*m_rs), kDraws);
    auto& variants = materials.Variants();
    ASSERT_GT(variants.PendingVariantCompileCount(), 0u);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    ASSERT_FALSE(held.Jobs.empty());
    held.Jobs.clear();
    warm.Step(*m_rs);
    ASSERT_FALSE(held.Jobs.empty()) << "the scene must ask again for a dropped concrete build";

    size_t requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        warm.Step(*m_rs);
        requests = scope.Count();
    }
    if (Memory::Testing::kEngineAllocationsCounted)
    {
        RecordProperty("WarmPollRequests", static_cast<int>(requests));
        EXPECT_EQ(requests, 0u);
    }
    held.RunAll();
    warm.Step(*m_rs);
    EXPECT_TRUE(held.Jobs.empty());
}

// While an episode waits for a material that is not registered yet, each frame's step reads the views
// again and requests nothing: after the first step it allocates nothing.
TEST_F(MaterialPipelineCompilationTest, SceneWarmWaitingForAMaterialAllocatesNothingAfterItsFirstStep)
{
    auto& views = m_rs->Views();
    const auto view = views.AllocateView("Warm", views.AllocateCamera("Warm"));
    auto& pass = views.PerView(view);
    pass.DeclaredWorldPassKeywords = MaterialKeyword::ForwardPlus;
    pass.WorldColorFormatKey.ColorCount = 1;
    pass.WorldColorFormatKey.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    pass.WorldColorFormatKey.DepthFormat = TextureFormat::D32_FLOAT;
    Mesh mesh{};
    mesh.Vertices.resize(3);
    mesh.Vertices[1].Position[0] = 1.0f;
    mesh.Vertices[2].Position[1] = 1.0f;
    mesh.Indices = {0, 1, 2};
    const auto handle = m_rs->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);
    ASSERT_TRUE(handle.IsValid());

    auto& warm = m_rs->Materials().SceneWarm();
    warm.Note(handle, GUID::Generate());
    ASSERT_EQ(warm.Step(*m_rs), 0u);
    constexpr int kWaitingFrames = 8;
    size_t requests = 0;
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        for (int frame = 0; frame < kWaitingFrames; ++frame)
            warm.Step(*m_rs);
        requests = scope.Count();
    }
    EXPECT_EQ(warm.PendingCount(), 1u) << "the draw of a material that is not registered stops waiting";
    if (Memory::Testing::kEngineAllocationsCounted)
    {
        RecordProperty("WaitingStepRequests", static_cast<int>(requests));
        EXPECT_EQ(requests, 0u);
    }
}

// The scene warm (SceneDrawWarm) asks for the colour variant a world-pass draw records against before
// that draw: the variant compiles on the compile workers (inline here, with no job system), and once
// it publishes the device's build of its pipeline for the warmed pass formats is requested on a
// worker, never run on the calling thread. The draw then finds the variant cached under its own key.
TEST_F(MaterialPipelineCompilationTest, SceneWarm_CompilesTheDrawsVariantAndRequestsItsPipelineForThePass)
{
    MaterialDocument doc{};
    doc.materialName = "SceneWarmPBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());

    auto& variants = m_rs->Materials().Variants();
    HeldPipelineBuilds held(*m_device);
    PipelineFormatKey fk{};
    fk.ColorCount = 1;
    fk.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    fk.DepthFormat = TextureFormat::D32_FLOAT;
    const VertexAttributeFlags vf = VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor;
    const MaterialKeyword passKw = MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows;

    variants.WarmColorVariant(*mat, vf, PrimitiveTopology::TriangleList, passKw, FrontFace::CounterClockwise, ColorDepthTest::Material, fk);
    EXPECT_EQ(variants.PendingVariantCompileCount(), 1u) << "the warm queues the variant's compile";
    EXPECT_TRUE(held.Jobs.empty()) << "no pipeline can build before its variant has compiled";
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();

    // The key the draw path looks the variant up by.
    const auto key = variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, passKw, fk.RasterizationSamples, FrontFace::CounterClockwise, ColorDepthTest::Material);
    ASSERT_TRUE(variants.HasColorVariantForTesting(key)) << "the warm compiled a different variant than the draw asks for";
    const GraphicsPipelineId id = variants.SnapshotColorVariantForTesting(key).CurrentPipelineId;
    ASSERT_TRUE(id.IsValid());
    ASSERT_EQ(held.Jobs.size(), 1u) << "the published variant's pipeline build was not requested for the pass";
    EXPECT_FALSE(m_device->TryGetWarmGraphicsPipeline(id, fk).IsValid()) << "the build ran on the calling thread";
    held.RunAll();
    EXPECT_TRUE(m_device->TryGetWarmGraphicsPipeline(id, fk).IsValid())
        << "the warmed pipeline is not the one the pass draws with";
}

// WarmPrepassVariant compiles the camera-prepass depth variant on a miss, requests its backend
// pipeline for the warmed depth format at publish, and requests new format keys once published.
TEST_F(MaterialPipelineCompilationTest, SceneWarm_CompilesThePrepassVariantAndRequestsItsPipelineForThePass)
{
    MaterialDocument doc{};
    doc.materialName = "SceneWarmPrepassMask";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.alphaMode = MaterialAlphaMode::Mask;
    doc.doubleSided = true;
    doc.properties["alphaCutoff"] = 0.5f;
    Material* material = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(material, nullptr);

    auto& variants = m_rs->Materials().Variants();
    HeldPipelineBuilds held(*m_device);
    const VertexAttributeFlags vertexFlags = VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor;
    const MaterialKeyword prepassKeywords = kEntityDepthPassKeywords | MaterialKeyword::DepthOnlyFragment;

    // A format key without a depth format warms nothing.
    variants.WarmPrepassVariant(*material, vertexFlags, PrimitiveTopology::TriangleList, prepassKeywords,
                                FrontFace::CounterClockwise, PipelineFormatKey{});
    EXPECT_EQ(variants.PendingVariantCompileCount(), 0u);

    PipelineFormatKey formats1x{};
    formats1x.DepthFormat = TextureFormat::D32_FLOAT;
    formats1x.RasterizationSamples = 1u;
    variants.WarmPrepassVariant(*material, vertexFlags, PrimitiveTopology::TriangleList, prepassKeywords,
                                FrontFace::CounterClockwise, formats1x);
    EXPECT_EQ(variants.PendingVariantCompileCount(), 1u) << "the warm queues the prepass variant compile";
    EXPECT_TRUE(held.Jobs.empty()) << "no concrete pipeline can build before its variant publishes";
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();

    const PipelineVariantCache::VariantServeUnit* unit = variants.FindOrRequestPrepassVariant(
        *material, vertexFlags, PrimitiveTopology::TriangleList, prepassKeywords, FrontFace::CounterClockwise);
    ASSERT_NE(unit, nullptr) << "the warm compiled a different key than FindOrRequestPrepassVariant asks for";
    ASSERT_TRUE(unit->PipelineId.IsValid());
    ASSERT_EQ(held.Jobs.size(), 1u) << "the published prepass variant did not request its concrete pipeline build";
    EXPECT_FALSE(m_device->TryGetWarmGraphicsPipeline(unit->PipelineId, formats1x).IsValid())
        << "the concrete build ran on the calling thread";
    held.RunAll();
    EXPECT_TRUE(m_device->TryGetWarmGraphicsPipeline(unit->PipelineId, formats1x).IsValid())
        << "the warmed prepass pipeline is not the one the prepass draws with";

    // A second view with 4x MSAA reuses the published prepass variant and builds only the 4x concrete pipeline.
    PipelineFormatKey formats4x = formats1x;
    formats4x.RasterizationSamples = 4u;
    held.Jobs.clear();
    variants.WarmPrepassVariant(*material, vertexFlags, PrimitiveTopology::TriangleList, prepassKeywords,
                                FrontFace::CounterClockwise, formats4x);
    EXPECT_EQ(variants.PendingVariantCompileCount(), 0u) << "already-published prepass variant must not recompile";
    ASSERT_EQ(held.Jobs.size(), 1u) << "already-published prepass variant did not request the 4x concrete build";
    held.RunAll();
    EXPECT_TRUE(m_device->TryGetWarmGraphicsPipeline(unit->PipelineId, formats4x).IsValid());
}

namespace
{
// Ticks `tracker`; true while its shader.variant row has a waiting gate.
bool VariantGateWaits(SceneLoadTracker& tracker)
{
    SceneLoadTrackerTestAccess::Tick(tracker,std::chrono::steady_clock::now());
    for (const SceneLoadTracker::CategoryStatus& row : tracker.GetStatus().Categories)
        if (row.Id == "shader.variant")
            return row.WaitingGates != 0;
    ADD_FAILURE() << "the material system reports no shader.variant row";
    return false;
}
} // namespace

// The shader.variant gate waits while a draw's variant waits for its compile to be submitted,
// and again while the compiled variant waits to be published.
TEST_F(MaterialPipelineCompilationTest, ADrawVariantHoldsTheShaderVariantGateUntilItIsPublished)
{
    MaterialDocument doc{};
    doc.materialName = "VariantGatePBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    SceneLoadTracker tracker;
    m_rs->Materials().ReportLoadingWork(tracker);
    EXPECT_FALSE(VariantGateWaits(tracker));

    auto& variants = m_rs->Materials().Variants();
    PipelineFormatKey fk{};
    fk.ColorCount = 1;
    fk.ColorFormats[0] = TextureFormat::R16G16B16A16_FLOAT;
    fk.DepthFormat = TextureFormat::D32_FLOAT;
    const VertexAttributeFlags vf = VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor;
    const MaterialKeyword passKw = MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows;
    variants.WarmColorVariant(*mat, vf, PrimitiveTopology::TriangleList, passKw, FrontFace::CounterClockwise, ColorDepthTest::Material, fk);
    ASSERT_EQ(variants.PendingVariantCompileCount(), 1u);
    EXPECT_TRUE(VariantGateWaits(tracker)) << "a request that is not submitted does not hold";

    variants.SubmitPendingVariantCompiles();
    EXPECT_TRUE(VariantGateWaits(tracker)) << "a compiled variant that is not published does not hold";

    variants.ApplyPendingVariantPublishes();
    EXPECT_FALSE(VariantGateWaits(tracker));
}

// The scene's colour keys for a material: one head per mesh layout it draws on, and the crossfading
// tail (LodCrossfade, which the world pass adds per tail segment) only on a mesh with an LOD chain. A
// Mask material after a readable prepass also warms the head that tests Equal; its tail does not.
TEST_F(MaterialPipelineCompilationTest, SceneWarm_EnumeratesAHeadPerLayoutAndATailOnlyWithAnLodChain)
{
    MaterialDocument doc{};
    doc.materialName = "SceneKeysPBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    const Material* first = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    doc.materialName = "SceneKeysMaskPBR";
    doc.alphaMode = MaterialAlphaMode::Mask;
    const Material* second = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);

    const MaterialKeyword world = MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | MaterialKeyword::IBL;
    const VertexAttributeFlags plain = VertexAttributeFlags::StandardMesh;
    const VertexAttributeFlags tangent = VertexAttributeFlags::StandardMeshWithTangent;
    const MaterialKeyword head = world | MaterialKeyword::Instanced;

    const SceneColorDrawKeys firstKeys =
        EnumerateSceneColorDrawKeys(*first, plain, false, world, ReliefDepthSource::PrepassReadable);
    const SceneColorDrawKeys secondKeys =
        EnumerateSceneColorDrawKeys(*second, tangent, true, world, ReliefDepthSource::PrepassReadable);
    EXPECT_EQ(std::vector<SceneColorDrawKey>(firstKeys.begin(), firstKeys.end()),
              (std::vector<SceneColorDrawKey>{{plain, head}}));
    EXPECT_EQ(std::vector<SceneColorDrawKey>(secondKeys.begin(), secondKeys.end()),
              (std::vector<SceneColorDrawKey>{{tangent, head, ColorDepthTest::Material},
                                              {tangent, head, ColorDepthTest::EqualToPrepass},
                                              {tangent, head | MaterialKeyword::LodCrossfade, ColorDepthTest::Material}}));
}

// A Mask head's colour variant that tests the prepass's coverage tests depth Equal and writes none; the
// plain variant keeps the material's nearer-or-equal test and its depth write. Both run the same shader.
TEST_F(MaterialPipelineCompilationTest, AMaskCoverageColorVariantTestsDepthEqualAndWritesNone)
{
    MaterialDocument doc{};
    doc.materialName = "MaskCoveragePBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.alphaMode = MaterialAlphaMode::Mask;
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());

    auto& variants = m_rs->Materials().Variants();
    const VertexAttributeFlags vf = VertexAttributeFlags::StandardMesh;
    const MaterialKeyword passKw = MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows;
    const auto plainKey = variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, passKw, 1u, FrontFace::CounterClockwise, ColorDepthTest::Material);
    const auto coverageKey = variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, passKw, 1u, FrontFace::CounterClockwise,
        ColorDepthTest::EqualToPrepass);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    ASSERT_TRUE(variants.HasColorVariantForTesting(plainKey));
    ASSERT_TRUE(variants.HasColorVariantForTesting(coverageKey));

    const auto* plain =
        m_device->LookupGraphicsPipeline(variants.SnapshotColorVariantForTesting(plainKey).CurrentPipelineId);
    const auto* coverage =
        m_device->LookupGraphicsPipeline(variants.SnapshotColorVariantForTesting(coverageKey).CurrentPipelineId);
    ASSERT_NE(plain, nullptr);
    ASSERT_NE(coverage, nullptr);
    EXPECT_EQ(plain->DepthStencil.depthCompareOp, ReverseZ::kNearerOrEqual);
    EXPECT_TRUE(plain->DepthStencil.depthWriteEnable);
    EXPECT_EQ(coverage->DepthStencil.depthCompareOp, CompareOp::Equal);
    EXPECT_FALSE(coverage->DepthStencil.depthWriteEnable);
    EXPECT_TRUE(coverage->DepthStencil.depthTestEnable);
    ASSERT_TRUE(plain->PixelShader && coverage->PixelShader && plain->VertexShader && coverage->VertexShader);
    EXPECT_EQ(*plain->PixelShader, *coverage->PixelShader);
    EXPECT_EQ(*plain->VertexShader, *coverage->VertexShader);
}

// Depth mirror of the publish-gate success path: a depth-variant miss enqueues,
// dedupes, and the drain warms the depth cache (RunDepthVariantCompile body).
TEST_F(MaterialPipelineCompilationTest, PublishGate_DepthVariantMissEnqueuesAsync_DrainWarmsCache)
{
    MaterialDocument doc{};
    doc.materialName = "PublishGateDepthPBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());

    auto& variants = m_rs->Materials().Variants();
    const VertexAttributeFlags vf = VertexAttributeFlags::StandardMesh
        | VertexAttributeFlags::HasColor;
    const MaterialKeyword depthKw = MaterialKeyword::Instanced;

    const auto key = variants.EnqueueDepthVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, depthKw, /*sampleCount=*/1u,
        /*depthBiasEnable=*/false, /*depthClampEnable=*/false, FrontFace::CounterClockwise);
    EXPECT_FALSE(variants.HasDepthVariantForTesting(key));
    EXPECT_EQ(variants.PendingVariantCompileCount(), 1u);

    variants.EnqueueDepthVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, depthKw, 1u, false, false,
        FrontFace::CounterClockwise);
    EXPECT_EQ(variants.PendingVariantCompileCount(), 1u) << "depth in-flight compile deduped";

    const uint64_t before = variants.AsyncVariantCompileCount();
    variants.SubmitPendingVariantCompiles();

    EXPECT_EQ(variants.PendingVariantCompileCount(), 0u);
    EXPECT_FALSE(variants.HasDepthVariantForTesting(key))
        << "the compiled depth unit is queued for the serial apply";
    EXPECT_EQ(variants.AsyncVariantCompileCount(), before + 1u);

    variants.ApplyPendingVariantPublishes();
    EXPECT_TRUE(variants.HasDepthVariantForTesting(key))
        << "the serial apply must warm the depth variant cache";
}

// Each variant publish notifies the registered listener with the owning
// material's GUID (color and depth paths both). Render-once consumers
// (thumbnails) re-render on this signal: the publish-gate skips draws whose
// variant is still compiling, which self-heals for per-frame scene meshes but
// would leave a cached thumbnail blank forever.
TEST_F(MaterialPipelineCompilationTest, PublishGate_VariantPublishNotifiesListener)
{
    MaterialDocument doc{};
    doc.materialName = "PublishListenerPBR";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());

    auto& variants = m_rs->Materials().Variants();

    // The listener fires from the serial publish apply (after the unit is in the
    // cache); guard the vector anyway so the test matches subscriber contracts.
    std::mutex publishedMutex;
    std::vector<GUID> published;
    EventSubscription publishedSub = variants.VariantPublished.Subscribe(
        [&](const GUID& publishedGuid)
        {
            std::lock_guard lock(publishedMutex);
            published.push_back(publishedGuid);
        });

    const VertexAttributeFlags vf = VertexAttributeFlags::StandardMesh
        | VertexAttributeFlags::HasColor;
    variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList,
        MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows,
        /*sampleCount=*/1u, FrontFace::CounterClockwise, ColorDepthTest::Material);
    {
        std::lock_guard lock(publishedMutex);
        EXPECT_TRUE(published.empty()) << "enqueue alone must not publish";
    }

    variants.SubmitPendingVariantCompiles();
    {
        std::lock_guard lock(publishedMutex);
        EXPECT_TRUE(published.empty())
            << "the event fires when the unit lands in the cache (serial apply), "
               "not when the compile finishes — a listener reacting earlier would "
               "still miss the variant";
    }
    variants.ApplyPendingVariantPublishes();
    {
        std::lock_guard lock(publishedMutex);
        ASSERT_EQ(published.size(), 1u) << "color variant publish must notify once";
        EXPECT_EQ(published[0], guid);
    }

    variants.EnqueueDepthVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, MaterialKeyword::Instanced,
        /*sampleCount=*/1u, /*depthBiasEnable=*/false, /*depthClampEnable=*/false,
        FrontFace::CounterClockwise);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    {
        std::lock_guard lock(publishedMutex);
        ASSERT_EQ(published.size(), 2u) << "depth variant publish must notify too";
        EXPECT_EQ(published[1], guid);
    }

    // The subscription must not outlive `published`; drop it before TearDown.
    publishedSub.Reset();
}

// Failure-path marker clearing (RAII guard): a depth variant whose surface can't
// compile must clear its in-flight marker on the RunDepthVariantCompile failure
// exit — otherwise the key is dedup-blocked forever (permanently dark draws). Depth
// has no base-invalid short-circuit, so a bogus surface reaches RunDepthVariantCompile.
TEST_F(MaterialPipelineCompilationTest, PublishGate_DepthVariantCompileFailure_ClearsMarker)
{
    MaterialDocument doc{};
    doc.materialName = "PublishGateBogusDepth";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/__ge_nonexistent_bogus__.glsl"; // never resolves -> compile fails

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr); // registered even though the base compile fails

    auto& variants = m_rs->Materials().Variants();
    const VertexAttributeFlags vf = VertexAttributeFlags::StandardMesh;
    const MaterialKeyword depthKw = MaterialKeyword::Instanced;

    const auto key = variants.EnqueueDepthVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, depthKw, /*sampleCount=*/1u,
        /*depthBiasEnable=*/false, /*depthClampEnable=*/false, FrontFace::CounterClockwise);
    EXPECT_EQ(variants.PendingVariantCompileCount(), 1u);

    const uint64_t before = variants.AsyncVariantCompileCount();
    variants.SubmitPendingVariantCompiles(); // inline -> RunDepthVariantCompile fails

    EXPECT_EQ(variants.PendingVariantCompileCount(), 0u) << "drain consumes the queue";
    EXPECT_FALSE(variants.HasDepthVariantForTesting(key)) << "a failed compile warms nothing";
    EXPECT_EQ(variants.AsyncVariantCompileCount(), before) << "a failed compile is not counted";

    // The marker MUST have cleared on the failure exit — a re-enqueue of the same
    // key must NOT be dedup-blocked (else the draw is permanently dark).
    variants.EnqueueDepthVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, depthKw, 1u, false, false,
        FrontFace::CounterClockwise);
    EXPECT_EQ(variants.PendingVariantCompileCount(), 1u)
        << "failure-path marker clear must allow re-enqueue (no permanent wedge)";
}

// A variant compile still running on a worker when its material unregisters
// queues its publish AFTER the pre-unregister purge, and the serial apply runs
// AFTER the eviction drain — so an unguarded apply would resurrect a cache row
// keyed on the freed Material* (an unreachable leak; a wrong-pipeline
// stale-serve if the address is reused). The apply must drop any record whose
// GUID no longer resolves in the registry, exactly like the base-pipeline
// publish drain: check the registry binding, never trust the captured pointer.
TEST_F(MaterialPipelineCompilationTest, PublishGate_LatePublishForUnregisteredMaterialDropped)
{
    MaterialDocument doc{};
    doc.materialName = "LatePublishGhost";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const auto realPid = mat->GetGraphicsPipelineId();
    const uint32_t version = mat->GetVersion();
    const uint64_t generation = m_rs->Materials().Registry().GetRegistrationGeneration(guid);
    ASSERT_NE(generation, 0u);

    auto& variants = m_rs->Materials().Variants();
    const PipelineVariantCache::InstancedVariantKey key{
        mat, VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor,
        /*SampleCount=*/1u,
        MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows,
        PrimitiveTopology::TriangleList};

    // Unregister BEFORE the publish is queued: the pre-unregister purge finds
    // nothing, exactly like a worker whose publish lands after the purge ran.
    // `mat` dangles from here on — the key carries it as an opaque address only.
    m_rs->Materials().Registry().Unregister(guid);
    ASSERT_EQ(m_rs->Materials().Registry().Find(guid), nullptr);

    variants.EnqueueColorVariantPublishForTesting(key, realPid, version, guid, generation);

    std::mutex publishedMutex;
    std::vector<GUID> published;
    EventSubscription publishedSub = variants.VariantPublished.Subscribe(
        [&](const GUID& publishedGuid)
        {
            std::lock_guard lock(publishedMutex);
            published.push_back(publishedGuid);
        });

    // Mirror BeginFrame's ordering: the unregister's eviction drains first,
    // then the publishes apply — the window the guard exists for.
    variants.DrainPendingEvictions();
    variants.ApplyPendingVariantPublishes();

    EXPECT_FALSE(variants.HasColorVariantForTesting(key))
        << "a late publish for an unregistered material must not re-insert a "
           "cache row keyed on the freed Material*";
    {
        std::lock_guard lock(publishedMutex);
        EXPECT_TRUE(published.empty())
            << "a dropped publish must not notify listeners for a dead GUID";
    }
    publishedSub.Reset();
}

// A compile submitted for one binding of a GUID publishes after the GUID is
// unregistered and registered again. The new Material can take the freed
// address, so the key and the version can both match it. The apply must drop
// the record because its registration generation is not the current one.
TEST_F(MaterialPipelineCompilationTest, PublishGate_LatePublishForSupersededRegistrationDropped)
{
    MaterialDocument doc{};
    doc.materialName = "LatePublishSuperseded";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    MaterialRegistry& registry = m_rs->Materials().Registry();
    Material* first = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(first, nullptr);
    const auto stalePid = first->GetGraphicsPipelineId();
    ASSERT_TRUE(stalePid.IsValid());
    const uint64_t staleGeneration = registry.GetRegistrationGeneration(guid);

    registry.Unregister(guid);
    Material* second = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(second, nullptr);
    ASSERT_GT(registry.GetRegistrationGeneration(guid), staleGeneration);

    // The key names the live Material, as it does when the address is reused.
    auto& variants = m_rs->Materials().Variants();
    const PipelineVariantCache::InstancedVariantKey key{
        second, VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor,
        /*SampleCount=*/1u,
        MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows,
        PrimitiveTopology::TriangleList};
    variants.EnqueueColorVariantPublishForTesting(key, stalePid, second->GetVersion(), guid, staleGeneration);

    variants.DrainPendingEvictions();
    variants.ApplyPendingVariantPublishes();

    EXPECT_FALSE(variants.HasColorVariantForTesting(key))
        << "a publish for a superseded registration must not serve the new Material";
}

// A draw the publish gate skipped draws once its variant publishes, so the
// publish moves the pipeline readiness epoch that frame-keeping consumers (a
// scene reflection probe's capture) recapture on. A publish the apply drops
// makes nothing drawable and leaves the epoch alone.
TEST_F(MaterialPipelineCompilationTest, PublishGate_LandedPublishMovesPipelineReadinessEpoch)
{
    MaterialDocument doc{};
    doc.materialName = "ReadinessEpoch";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());

    auto& variants = m_rs->Materials().Variants();
    const PipelineVariantCache::InstancedVariantKey key{
        mat, VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor,
        /*SampleCount=*/1u,
        MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows,
        PrimitiveTopology::TriangleList};

    // Read the way a scene reflection probe reads it, so the wire into its
    // recapture schedule is covered too.
    constexpr uint64_t kWorld = 1;
    const uint64_t before = SceneProbeWorldEpochs::Read(*m_rs, kWorld).Pipelines;
    variants.EnqueueColorVariantPublishForTesting(key, mat->GetGraphicsPipelineId(), mat->GetVersion(), guid,
                                                  m_rs->Materials().Registry().GetRegistrationGeneration(guid));
    variants.ApplyPendingVariantPublishes();
    ASSERT_TRUE(variants.HasColorVariantForTesting(key));
    const uint64_t afterLanded = SceneProbeWorldEpochs::Read(*m_rs, kWorld).Pipelines;
    EXPECT_GT(afterLanded, before) << "a landed publish makes a skipped draw drawable";

    const GUID goneGuid = GUID::Generate();
    variants.EnqueueColorVariantPublishForTesting(key, mat->GetGraphicsPipelineId(), mat->GetVersion(), goneGuid,
                                                  /*registrationGeneration=*/0);
    variants.ApplyPendingVariantPublishes();
    EXPECT_EQ(SceneProbeWorldEpochs::Read(*m_rs, kWorld).Pipelines, afterLanded)
        << "a publish for a material that is not registered is dropped and lands nothing";
}

// A publish of a newer material version with an equal pipeline id replaces the meta and set layouts of the
// current unit, so it moves the cache epoch that kept spans read. A publish that lands an equal unit again does not.
TEST_F(MaterialPipelineCompilationTest, PublishGate_AnEqualIdPublishOfANewerVersionMovesTheCacheEpoch)
{
    MaterialDocument doc{};
    doc.materialName = "EqualIdRepublish";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());
    const uint64_t generation = m_rs->Materials().Registry().GetRegistrationGeneration(guid);

    auto& variants = m_rs->Materials().Variants();
    const PipelineVariantCache::InstancedVariantKey key{
        mat, VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor,
        /*SampleCount=*/1u,
        MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows,
        PrimitiveTopology::TriangleList};
    const auto pipelineId = mat->GetGraphicsPipelineId();
    variants.EnqueueColorVariantPublishForTesting(key, pipelineId, mat->GetVersion(), guid, generation);
    variants.ApplyPendingVariantPublishes();
    ASSERT_TRUE(variants.HasColorVariantForTesting(key));

    const uint64_t beforeRepublish = variants.GetCacheEpoch();
    variants.EnqueueColorVariantPublishForTesting(key, pipelineId, mat->GetVersion() + 1u, guid, generation);
    variants.ApplyPendingVariantPublishes();
    const auto republished = variants.SnapshotColorVariantForTesting(key);
    ASSERT_EQ(republished.CurrentPipelineId.Value, pipelineId.Value);
    ASSERT_EQ(republished.MaterialVersion, mat->GetVersion() + 1u);
    const uint64_t afterRepublish = variants.GetCacheEpoch();
    EXPECT_NE(afterRepublish, beforeRepublish) << "the publish replaced the meta and set layouts of the current unit";

    variants.EnqueueColorVariantPublishForTesting(key, pipelineId, mat->GetVersion() + 1u, guid, generation);
    variants.ApplyPendingVariantPublishes();
    EXPECT_EQ(variants.GetCacheEpoch(), afterRepublish) << "a publish of the unit that the entry holds keeps it";
}

// A variant republish (a material edit while the old unit is on screen) must
// not rewrite the live cache node outside the serial apply window: record
// threads read entry fields and hold stale-serve pointers without the lock, so
// a compile-side write would race them for the whole rebuild window. The
// compiled unit stays queued until ApplyPendingVariantPublishes runs; the
// apply then serves the new unit and retains the replaced one whole —
// pipeline, meta and set layouts — for coherent stale-serve.
TEST_F(MaterialPipelineCompilationTest, VariantRepublish_RewritesLiveEntryOnlyInSerialApply)
{
    MaterialDocument doc{};
    doc.materialName = "RepublishSerial";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());

    auto& variants = m_rs->Materials().Variants();
    const VertexAttributeFlags vf = VertexAttributeFlags::StandardMesh;
    const MaterialKeyword passKw = MaterialKeyword::ForwardPlus
        | MaterialKeyword::Instanced | MaterialKeyword::Shadows;

    // First publication: compile + apply — the entry serves unit A.
    const auto key = variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, passKw, /*sampleCount=*/1u,
        FrontFace::CounterClockwise, ColorDepthTest::Material);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    const auto unitA = variants.SnapshotColorVariantForTesting(key);
    ASSERT_TRUE(unitA.CurrentPipelineId.IsValid());

    // Hot-reload edit: re-register with a document whose variant compiles to a
    // DIFFERENT pipeline (in-place re-registration recompiles the base and
    // bumps the version); the record path's re-miss enqueues the same key at
    // the new version.
    MaterialDocument edited = doc;
    edited.lightingModel = "Unlit";
    edited.surfaceShader = "Surfaces/unlit_solid.glsl";
    ASSERT_EQ(m_rs->Materials().RegisterMaterialFromDocument(guid, edited), mat)
        << "re-registration must refresh the material in place";
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());

    variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, passKw, 1u,
        FrontFace::CounterClockwise, ColorDepthTest::Material);
    variants.SubmitPendingVariantCompiles(); // inline compile ran; publish queued

    const auto beforeApply = variants.SnapshotColorVariantForTesting(key);
    EXPECT_EQ(beforeApply.CurrentPipelineId.Value, unitA.CurrentPipelineId.Value)
        << "the compile path must not rewrite the live entry outside the serial window";
    EXPECT_EQ(beforeApply.MaterialVersion, unitA.MaterialVersion)
        << "the queued republish must stay invisible to record threads until the apply";

    variants.ApplyPendingVariantPublishes();
    const auto afterApply = variants.SnapshotColorVariantForTesting(key);
    EXPECT_NE(afterApply.CurrentPipelineId.Value, unitA.CurrentPipelineId.Value)
        << "the serial apply must publish the recompiled unit";
    EXPECT_GT(afterApply.MaterialVersion, unitA.MaterialVersion);
    EXPECT_EQ(afterApply.PreviousPipelineId.Value, unitA.CurrentPipelineId.Value)
        << "the replaced unit must be retained whole for coherent stale-serve";
}

// T19, the observable half: through a recompile window the cache serves the
// retained previous unit for the passes whose new pipeline is still cold, so
// the generation a draw renders is a property of the UNIT it bound, not of
// the entry. The previous unit must therefore keep naming the generation it
// was compiled against after the republish — otherwise a colour draw served
// from it and a depth draw served from the new unit would report the same
// generation and their disagreement would be invisible.
TEST_F(MaterialPipelineCompilationTest, VariantRepublish_PreviousUnitKeepsItsOwnGeneration)
{
    MaterialDocument doc{};
    doc.materialName = "RepublishGeneration";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetGraphicsPipelineId().IsValid());

    auto& variants = m_rs->Materials().Variants();
    const VertexAttributeFlags vf = VertexAttributeFlags::StandardMesh;
    const MaterialKeyword passKw = MaterialKeyword::ForwardPlus
        | MaterialKeyword::Instanced | MaterialKeyword::Shadows;

    const auto key = variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, passKw, /*sampleCount=*/1u,
        FrontFace::CounterClockwise, ColorDepthTest::Material);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();
    const auto unitA = variants.SnapshotColorVariantForTesting(key);
    ASSERT_TRUE(unitA.CurrentPipelineId.IsValid());
    EXPECT_EQ(unitA.MaterialVersion, mat->GetVersion())
        << "the first unit is compiled against the live version";
    EXPECT_EQ(unitA.PreviousMaterialVersion, 0u) << "no previous unit before a republish";

    MaterialDocument edited = doc;
    edited.lightingModel = "Unlit";
    edited.surfaceShader = "Surfaces/unlit_solid.glsl";
    ASSERT_EQ(m_rs->Materials().RegisterMaterialFromDocument(guid, edited), mat);
    ASSERT_GT(mat->GetVersion(), unitA.MaterialVersion) << "precondition: the edit recompiled";

    variants.EnqueueColorVariantCompileForTesting(
        *mat, vf, PrimitiveTopology::TriangleList, passKw, 1u, FrontFace::CounterClockwise, ColorDepthTest::Material);
    variants.SubmitPendingVariantCompiles();
    variants.ApplyPendingVariantPublishes();

    const auto afterApply = variants.SnapshotColorVariantForTesting(key);
    ASSERT_EQ(afterApply.PreviousPipelineId.Value, unitA.CurrentPipelineId.Value);
    EXPECT_EQ(afterApply.MaterialVersion, mat->GetVersion())
        << "the new unit names the generation it was compiled against";
    EXPECT_EQ(afterApply.PreviousMaterialVersion, unitA.MaterialVersion)
        << "the retained unit still names ITS generation, not the replacement's";
    EXPECT_NE(afterApply.PreviousMaterialVersion, afterApply.MaterialVersion)
        << "the two units a recompile window can serve are distinguishable";
}

// ---- Runtime Mask demotion (alpha source provably cannot discard) ----
//
// RegisterMaterialFromDocument demotes a Mask document whose opacity is
// provably constant 1 to Opaque on its registration-local copy: the runtime
// material loses AlphaTest, while the authored document (passed by const&)
// is never mutated. Every gate failure keeps the authored Mask.

namespace {
MaterialDocument MakeProvablyOpaqueMaskDoc()
{
    MaterialDocument doc{};
    doc.materialName = "MaskDemotion";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.ignoreVertexColor = true;
    doc.alphaMode = MaterialAlphaMode::Mask;
    doc.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 1.0f};
    doc.properties["alphaCutoff"] = 0.5f;
    return doc;
}
} // namespace

TEST_F(MaterialBridgeIntegrationTest, MaskDemotion_ProvablyOpaqueRegistersAsOpaque)
{
    const MaterialDocument doc = MakeProvablyOpaqueMaskDoc();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Opaque);
    // The demotion must reach the variant key too, or depth/shadow paths
    // would still compile the discard-mode variant.
    EXPECT_FALSE(HasKeyword(mat->GetVariantKey().materialKeywords, MaterialKeyword::AlphaTest));
    // The authored document is untouched — registration demotes a local copy.
    EXPECT_EQ(doc.alphaMode, MaterialAlphaMode::Mask);
}

TEST_F(MaterialBridgeIntegrationTest, MaskDemotion_ReRegistrationStaysDemoted)
{
    const MaterialDocument doc = MakeProvablyOpaqueMaskDoc();
    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Opaque);
    Material* again = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    EXPECT_EQ(again, mat);
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Opaque);
}

// A document carrying BOTH a builtin surfaceShader and a
// surface graph compiles the GRAPH (ResolveSurfaceShaderFromGraph overwrites
// surfaceShader), and graph opacity can be procedural. Coexistence must
// disqualify demotion regardless of what surfaceShader says.
TEST_F(MaterialBridgeIntegrationTest, MaskDemotion_SurfaceGraphCoexistenceKeepsMask)
{
    MaterialDocument doc = MakeProvablyOpaqueMaskDoc();
    doc.surfaceGraph = "Graphs/procedural_opacity.glsl";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Mask);
    EXPECT_TRUE(HasKeyword(mat->GetVariantKey().materialKeywords, MaterialKeyword::AlphaTest));
}

TEST_F(MaterialBridgeIntegrationTest, MaskDemotion_SurfaceGraphGuidCoexistenceKeepsMask)
{
    MaterialDocument doc = MakeProvablyOpaqueMaskDoc();
    doc.surfaceGraphGuid = "12345678-1234-1234-1234-123456789abc";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Mask);
}

TEST_F(MaterialBridgeIntegrationTest, MaskDemotion_CustomSurfaceShaderKeepsMask)
{
    MaterialDocument doc = MakeProvablyOpaqueMaskDoc();
    doc.surfaceShader = "Surfaces/my_custom_surface.glsl";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Mask);
}

TEST_F(MaterialBridgeIntegrationTest, MaskDemotion_VertexColorVariantKeepsMask)
{
    MaterialDocument doc = MakeProvablyOpaqueMaskDoc();
    doc.ignoreVertexColor = false;
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Mask);
}

TEST_F(MaterialBridgeIntegrationTest, MaskDemotion_AttenuatingBaseColorAlphaKeepsMask)
{
    MaterialDocument doc = MakeProvablyOpaqueMaskDoc();
    doc.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 0.5f};
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Mask);
}

TEST_F(MaterialBridgeIntegrationTest, MaskDemotion_OpacityPropertyKeepsMask)
{
    // "opacity" overwrites baseColor.a at registration
    // (SyncMaterialOpacityFromDocument), so it attenuates the alpha test.
    MaterialDocument doc = MakeProvablyOpaqueMaskDoc();
    doc.properties["opacity"] = 0.5f;
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Mask);
}

TEST_F(MaterialBridgeIntegrationTest, MaskDemotion_NearOneCutoffKeepsMask)
{
    MaterialDocument doc = MakeProvablyOpaqueMaskDoc();
    doc.properties["alphaCutoff"] = 0.995f;
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Mask);
}

TEST_F(MaterialBridgeIntegrationTest, MaskDemotion_UnresolvableAlbedoTextureKeepsMask)
{
    // An albedo slot that cannot be resolved to a probe-able file must keep
    // the authored Mask. In this headless harness (no EngineCore/AssetManager)
    // EVERY texture ref is unresolvable; the embedded-style ref form is used
    // because the registration bind loop's headless fallback
    // (TextureService::BindMaterialTextureRef -> GetOrUpload) AVs on unknown
    // raw GUIDs here — a pre-existing harness hazard unrelated to demotion.
    MaterialDocument doc = MakeProvablyOpaqueMaskDoc();
    doc.textures["albedoMap"] = "__embedded__:0";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Mask);
}

// ---- "This material can never draw" registration warning ----
//
// A Mask material whose opacity cannot reach its own cutoff discards every
// fragment. Registration reports it and NEVER repairs it: an automatic clamp or
// demotion would make invisible-and-free content indistinguishable from content
// that works, which is exactly how this class of bug survives.

namespace {
// A material that renders nothing: authored tint alpha 18/255 against a 0.5 clip.
MaterialDocument MakeAlwaysDiscardingMaskDoc()
{
    MaterialDocument doc{};
    doc.materialName = "Emissive_Fade_01";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.ignoreVertexColor = true;
    doc.alphaMode = MaterialAlphaMode::Mask;
    doc.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 0.0705882f};
    doc.properties["alphaCutoff"] = 0.5f;
    return doc;
}

// Counts registration warnings that name a material as unable to draw.
class CannotDrawWarningCounter
{
  public:
    CannotDrawWarningCounter()
    {
        Logger::Log::Initialize({});
        auto sink = std::make_unique<Logger::CallbackSink>();
        sink->RegisterCallback([count = m_Count](const Logger::LogMessage& msg) {
            if (msg.Message.find("can never draw") != std::string::npos)
                count->fetch_add(1);
        });
        Logger::Log::AddSink(std::move(sink));
    }

    int Count() const
    {
        Logger::Log::Flush();
        return m_Count->load();
    }

  private:
    std::shared_ptr<std::atomic<int>> m_Count = std::make_shared<std::atomic<int>>(0);
};
} // namespace

TEST_F(MaterialBridgeIntegrationTest, CannotDraw_MaskBelowCutoffWarns)
{
    CannotDrawWarningCounter warnings;
    const MaterialDocument doc = MakeAlwaysDiscardingMaskDoc();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(warnings.Count(), 1);
    // Warn, never mutate: the material must register exactly as authored so the
    // defect stays visible to the inspector and to the next reader of the asset.
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Mask);
    EXPECT_FLOAT_EQ(mat->GetFloat(HashStringId("alphaCutoff")), 0.5f);
}

TEST_F(MaterialBridgeIntegrationTest, CannotDraw_ExtendedSurfaceMaskBelowCutoffWarns)
{
    CannotDrawWarningCounter warnings;
    // standard_pbr_extended derives opacity exactly like standard_pbr
    // (albedo.a * uBaseColor.a * vertexColor.a), so the bound holds there too;
    // dropping it from the analysable set would silence real cannot-draw
    // content authored against the extended surface.
    MaterialDocument doc = MakeAlwaysDiscardingMaskDoc();
    doc.surfaceShader = "Surfaces/standard_pbr_extended.glsl";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_EQ(warnings.Count(), 1);
    EXPECT_EQ(mat->GetAlphaMode(), MaterialAlphaMode::Mask) << "warn, never mutate";
}

TEST_F(MaterialBridgeIntegrationTest, CannotDraw_WarnsOncePerMaterialNotPerRegistration)
{
    CannotDrawWarningCounter warnings;
    const MaterialDocument doc = MakeAlwaysDiscardingMaskDoc();
    const GUID guid = GUID::Generate();
    // Runtime materials (particle emitters) re-register every frame; a per-frame
    // duplicate of this line would drown the log it is supposed to surface in.
    for (int i = 0; i < 5; ++i)
        ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(guid, doc), nullptr);
    EXPECT_EQ(warnings.Count(), 1);
}

TEST_F(MaterialBridgeIntegrationTest, CannotDraw_ReportsAgainAfterRepairAndRelapse)
{
    CannotDrawWarningCounter warnings;
    const GUID guid = GUID::Generate();
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(
                  guid, MakeAlwaysDiscardingMaskDoc()), nullptr);
    ASSERT_EQ(warnings.Count(), 1);

    MaterialDocument fixed = MakeAlwaysDiscardingMaskDoc();
    fixed.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 1.0f};
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(guid, fixed), nullptr);
    EXPECT_EQ(warnings.Count(), 1) << "a repaired material must not re-report";

    // Relapse: the dedup entry has to clear on recovery, or the second breakage
    // is silent forever.
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(
                  guid, MakeAlwaysDiscardingMaskDoc()), nullptr);
    EXPECT_EQ(warnings.Count(), 2);
}

TEST_F(MaterialBridgeIntegrationTest, CannotDraw_VertexColorMaterialIsNotProvable)
{
    CannotDrawWarningCounter warnings;
    // Vertex colour is R32G32B32A32_FLOAT and therefore unbounded: without
    // ignoreVertexColor a mesh carrying COLOR_0 can multiply opacity back above
    // the cutoff, so nothing is proven and nothing may be reported.
    MaterialDocument doc = MakeAlwaysDiscardingMaskDoc();
    doc.ignoreVertexColor = false;
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc), nullptr);
    EXPECT_EQ(warnings.Count(), 0);
}

TEST_F(MaterialBridgeIntegrationTest, CannotDraw_CustomSurfaceShaderIsNotProvable)
{
    CannotDrawWarningCounter warnings;
    // A foreign surface may derive opacity from anything, so albedo.a *
    // uBaseColor.a stops bounding the product.
    MaterialDocument doc = MakeAlwaysDiscardingMaskDoc();
    doc.surfaceShader = "Surfaces/my_custom_surface.glsl";
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc), nullptr);
    EXPECT_EQ(warnings.Count(), 0);
}

TEST_F(MaterialBridgeIntegrationTest, CannotDraw_SurfaceGraphGuidMaterialIsNotProvable)
{
    CannotDrawWarningCounter warnings;
    // A surface graph overwrites surfaceShader at resolve and may derive
    // opacity from anything, so whatever surfaceShader says, nothing is proven
    // and nothing may be reported.
    MaterialDocument doc = MakeAlwaysDiscardingMaskDoc();
    doc.surfaceGraphGuid = "12345678-1234-1234-1234-123456789abc";
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc), nullptr);
    EXPECT_EQ(warnings.Count(), 0);
}

TEST_F(MaterialBridgeIntegrationTest, CannotDraw_NonMaskModesNeverWarn)
{
    CannotDrawWarningCounter warnings;
    for (const MaterialAlphaMode mode :
         {MaterialAlphaMode::Opaque, MaterialAlphaMode::Blend})
    {
        MaterialDocument doc = MakeAlwaysDiscardingMaskDoc();
        doc.alphaMode = mode;
        ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc), nullptr);
    }
    // No alpha test is compiled in, so a low alpha is a legitimate authoring
    // choice (Blend fades; Opaque ignores alpha outright).
    EXPECT_EQ(warnings.Count(), 0);
}

TEST_F(MaterialBridgeIntegrationTest, CannotDraw_ShadowOnlyLightingModelIsSilent)
{
    CannotDrawWarningCounter warnings;
    // ShadowOnly forces the EFFECTIVE alpha mode to Blend
    // (GetEffectiveMaterialAlphaMode), so no AlphaTest keyword and no discard
    // are ever compiled; the authored alphaMode=Mask must not be consulted
    // directly, or a working shadow catcher gets reported as unable to draw.
    MaterialDocument doc = MakeAlwaysDiscardingMaskDoc();
    doc.lightingModel = "ShadowOnly";
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc), nullptr);
    EXPECT_EQ(warnings.Count(), 0);
}

TEST_F(MaterialBridgeIntegrationTest, CannotDraw_OpacityAtCutoffDrawsAndIsSilent)
{
    CannotDrawWarningCounter warnings;
    // The fragment test is strict `<`, so opacity exactly AT the cutoff draws.
    MaterialDocument doc = MakeAlwaysDiscardingMaskDoc();
    doc.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 0.5f};
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc), nullptr);
    EXPECT_EQ(warnings.Count(), 0);
}

TEST_F(MaterialBridgeIntegrationTest, CannotDraw_NonFiniteCutoffIsNotProvable)
{
    CannotDrawWarningCounter warnings;
    // Every ordered comparison against NaN is false, so an unchecked NaN would
    // read as "draws fine" by accident rather than by decision.
    MaterialDocument doc = MakeAlwaysDiscardingMaskDoc();
    doc.properties["alphaCutoff"] = std::numeric_limits<float>::quiet_NaN();
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc), nullptr);
    EXPECT_EQ(warnings.Count(), 0);
}

TEST_F(MaterialBridgeIntegrationTest, CannotDraw_CutoffIsClampedLikeTheShader)
{
    CannotDrawWarningCounter warnings;
    // The fragment stage tests against clamp(alphaCutoff, 0, 1), so an authored
    // 2.0 tests at 1.0 and an opacity of 1.5 still draws. Comparing against the
    // raw 2.0 would report a material that renders perfectly well.
    MaterialDocument doc = MakeAlwaysDiscardingMaskDoc();
    doc.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 1.0f};
    doc.properties["opacity"] = 1.5f;
    doc.properties["alphaCutoff"] = 2.0f;
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), doc), nullptr);
    EXPECT_EQ(warnings.Count(), 0);

    // Below the clamped cutoff, the same authored 2.0 does report.
    MaterialDocument failing = doc;
    failing.properties["opacity"] = 0.25f;
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), failing), nullptr);
    EXPECT_EQ(warnings.Count(), 1);
}

// ---- Color-class map staleness across re-registration ----

TEST_F(MaterialBridgeIntegrationTest, ColorClass_ReRegistrationRetiresAStaleMerge)
{
    auto makeMergeableDoc = [](const char* name) {
        MaterialDocument doc{};
        doc.materialName = name;
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "Surfaces/standard_pbr.glsl";
        doc.alphaMode = MaterialAlphaMode::Opaque;
        doc.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 1.0f};
        return doc;
    };

    const GUID guidA = GUID::Generate();
    const GUID guidB = GUID::Generate();
    Material* matA = m_rs->Materials().RegisterMaterialFromDocument(guidA, makeMergeableDoc("A"));
    Material* matB = m_rs->Materials().RegisterMaterialFromDocument(guidB, makeMergeableDoc("B"));
    ASSERT_NE(matA, nullptr);
    ASSERT_NE(matB, nullptr);
    const uint32_t idxA = matA->GetGpuSceneMaterialIndex();
    const uint32_t idxB = matB->GetGpuSceneMaterialIndex();

    {
        const std::span<const uint32_t> classes = m_rs->Materials().MaterialColorClassSpan();
        ASSERT_GT(classes.size(), std::max(idxA, idxB));
        ASSERT_EQ(classes[idxA], classes[idxB])
            << "identical PSO signatures must share one color class";
        ASSERT_NE(classes[idxA], idxA) << "a merged material does not keep its identity row";
    }

    // Flipping alphaMode makes A material-dependent, so it must fall out of the
    // merge. The cache is keyed on the index-mapping generation, which a
    // re-registration does not move, so without an explicit invalidation the span
    // still reports A as merged and the batch binds B's pipeline for A's draws.
    MaterialDocument masked = makeMergeableDoc("A");
    masked.alphaMode = MaterialAlphaMode::Mask;
    ASSERT_EQ(m_rs->Materials().RegisterMaterialFromDocument(guidA, masked), matA);
    ASSERT_EQ(matA->GetAlphaMode(), MaterialAlphaMode::Mask)
        << "the flip must reach the runtime material, or this asserts nothing";
    {
        const std::span<const uint32_t> classes = m_rs->Materials().MaterialColorClassSpan();
        EXPECT_EQ(classes[idxA], idxA)
            << "stale color class: Mask is material-dependent and owns its identity row";
    }
}

TEST_F(MaterialBridgeIntegrationTest, ColorClass_IgnoreVertexColorFlipRetiresAStaleMerge)
{
    // ignoreVertexColor rides the class signature (it strips HasColor, so a
    // merged batch would bind the representative's vertex-colour variant) but is
    // NOT one of the re-registration's pipeline-affecting fields, so an
    // invalidation derived from that flag set would miss this case entirely.
    auto makeDoc = [](const char* name, bool ignoreVertexColor) {
        MaterialDocument doc{};
        doc.materialName = name;
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "Surfaces/standard_pbr.glsl";
        doc.alphaMode = MaterialAlphaMode::Opaque;
        doc.ignoreVertexColor = ignoreVertexColor;
        doc.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 1.0f};
        return doc;
    };

    const GUID guidA = GUID::Generate();
    const GUID guidB = GUID::Generate();
    Material* matA = m_rs->Materials().RegisterMaterialFromDocument(guidA, makeDoc("A", false));
    Material* matB = m_rs->Materials().RegisterMaterialFromDocument(guidB, makeDoc("B", false));
    ASSERT_NE(matA, nullptr);
    ASSERT_NE(matB, nullptr);
    const uint32_t idxA = matA->GetGpuSceneMaterialIndex();
    const uint32_t idxB = matB->GetGpuSceneMaterialIndex();

    {
        const std::span<const uint32_t> classes = m_rs->Materials().MaterialColorClassSpan();
        ASSERT_GT(classes.size(), std::max(idxA, idxB));
        ASSERT_EQ(classes[idxA], classes[idxB]);
    }

    ASSERT_EQ(m_rs->Materials().RegisterMaterialFromDocument(guidA, makeDoc("A", true)), matA);
    ASSERT_TRUE(matA->IgnoresVertexColor())
        << "the flip must reach the runtime material, or this asserts nothing";
    {
        const std::span<const uint32_t> classes = m_rs->Materials().MaterialColorClassSpan();
        EXPECT_NE(classes[idxA], classes[idxB])
            << "stale color class: the two materials no longer share a PSO signature";
    }
}

// ---- Unknown texture keys in .material documents ----
//
// A hand-edited document key that names no texture slot (neither a surface
// @texture declaration nor a well-known ladder name) must never abort the
// editor. The document paths skip the texture with one warning naming the key
// and the valid candidates; the material registers and renders with its
// remaining/default textures. Live crash shape this locks down: a document
// with textures{"baseColorMap"} on Surfaces/standard_pbr.glsl aborted at
// Material::SetBindlessTextureIndex ("Unknown texture slot name") on the main
// thread the moment the texture decode completed.

namespace
{
// Captures warnings about unknown document texture keys (same idiom as
// CannotDrawWarningCounter below: the sink outlives the capture, so state is
// shared_ptr-owned).
class UnknownKeyWarningCapture
{
  public:
    explicit UnknownKeyWarningCapture(const GUID& materialGuid)
    {
        Logger::Log::Initialize({});
        auto sink = std::make_unique<Logger::CallbackSink>();
        sink->RegisterCallback([state = m_State, materialTag = "(" + materialGuid.ToString() + ")"](const Logger::LogMessage& msg) {
            if (msg.Message.find("unknown texture key") != std::string::npos &&
                msg.Message.find(materialTag) != std::string::npos)
            {
                std::lock_guard lock(state->Mutex);
                state->Messages.push_back(msg.Message);
            }
        });
        Logger::Log::AddSink(std::move(sink));
    }

    int Count() const
    {
        Logger::Log::Flush();
        std::lock_guard lock(m_State->Mutex);
        return static_cast<int>(m_State->Messages.size());
    }

    std::string First() const
    {
        Logger::Log::Flush();
        std::lock_guard lock(m_State->Mutex);
        return m_State->Messages.empty() ? std::string{} : m_State->Messages.front();
    }

  private:
    struct State
    {
        std::mutex Mutex;
        std::vector<std::string> Messages;
    };
    std::shared_ptr<State> m_State = std::make_shared<State>();
};
} // namespace

TEST_F(MaterialBridgeIntegrationTest, UnknownTextureKey_RegistersSkipsAndWarnsOnce)
{
    const GUID guid = GUID::Generate();
    UnknownKeyWarningCapture warnings(guid);
    MaterialDocument doc{};
    doc.materialName = "UVGateChecker";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.textures["baseColorMap"] = GUID::Generate().ToString();

    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr) << "the material itself must register";

    GUID tracked{};
    EXPECT_FALSE(m_rs->Textures().MaterialTextureRefForTesting(guid, "baseColorMap"_sid, tracked))
        << "an unknown key must not track a texture ref — the decode-complete "
           "rebind would replay the bad name";
    ASSERT_EQ(warnings.Count(), 1);
    // The warning states the fix: it names the key and the valid candidates.
    EXPECT_NE(warnings.First().find("baseColorMap"), std::string::npos);
    EXPECT_NE(warnings.First().find("albedoMap"), std::string::npos);

    // Runtime materials (particle emitters) re-register every frame; the
    // report must stay one line per material+key, not one per application.
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(guid, doc), nullptr);
    EXPECT_EQ(warnings.Count(), 1);
}

TEST_F(MaterialBridgeIntegrationTest, UnknownTextureKey_WellKnownKeysStillBindWithoutWarning)
{
    const GUID guid = GUID::Generate();
    UnknownKeyWarningCapture warnings(guid);
    MaterialDocument doc{};
    doc.materialName = "WellKnownControl";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    doc.textures["albedoMap"] = "__embedded__:0"; // headless-safe live ref

    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    const uint32_t defaultIdx = mat->GetBindlessTextureIndex("albedoMap"_sid);

    // The decode-complete route a real texture load takes.
    TextureDesc td{};
    td.width = 1;
    td.height = 1;
    td.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    td.debugName = "WellKnownBind";
    const TextureHandle tex = m_device->CreateTexture(td);
    ASSERT_TRUE(tex.IsValid());
    m_rs->Textures().BindMaterialTexture(mat, "albedoMap"_sid, tex);

    EXPECT_EQ(mat->GetTexture("albedoMap"_sid), tex);
    EXPECT_NE(mat->GetBindlessTextureIndex("albedoMap"_sid), defaultIdx);
    EXPECT_EQ(warnings.Count(), 0);

    m_rs->Textures().DiscardTextureDeferred(tex);
    m_rs->Textures().FlushPendingUploads();
}

TEST_F(MaterialBridgeIntegrationTest, UnknownTextureKey_RelapseAfterDocumentRepairWarnsAgain)
{
    const GUID guid = GUID::Generate();
    UnknownKeyWarningCapture warnings(guid);
    MaterialDocument broken{};
    broken.materialName = "RepairRelapse";
    broken.lightingModel = "StandardPBR";
    broken.surfaceShader = "Surfaces/standard_pbr.glsl";
    broken.textures["baseColorMap"] = "__embedded__:0";

    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(guid, broken), nullptr);
    ASSERT_EQ(warnings.Count(), 1);

    // Repaired by DOCUMENT EDIT: the wrong key is renamed away, so validation
    // never visits it again — the dedup entry must clear on this apply.
    MaterialDocument repaired = broken;
    repaired.textures.clear();
    repaired.textures["albedoMap"] = "__embedded__:0";
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(guid, repaired), nullptr);
    EXPECT_EQ(warnings.Count(), 1) << "a repaired material must not re-report";

    // Relapse to the same wrong key: the second breakage must report, not be
    // silent forever (same contract as the cannot-draw warning).
    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(guid, broken), nullptr);
    EXPECT_EQ(warnings.Count(), 2);
}

// A slot whose path finds no texture is a missing texture. Each such slot says so once, also when the document is
// applied again by either route, and again when the document named another texture in between.
TEST_F(MaterialBridgeIntegrationTest, ATexturePathWithoutAFileWarnsOnceForEachSlot)
{
    const GUID guid = GUID::Generate();
    MaterialDocument lost{};
    lost.materialName = "Bark";
    lost.lightingModel = "StandardPBR";
    lost.surfaceShader = "Surfaces/standard_pbr.glsl";
    lost.textures["emissiveMap"] = "Textures/lost.png";
    lost.textures["normalMap"] = "Textures/lost.png";
    MaterialDocument cleared = lost;
    cleared.textures["emissiveMap"] = "";

    std::vector<std::string> log;
    const auto linesOf = [&log](std::string_view slot)
    {
        Logger::Log::Flush();
        return TestLog::CountLinesContaining(
            log, "no texture is at 'Textures/lost.png', the path of '" + std::string(slot) + "'");
    };
    TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);

    const Material* material = m_rs->Materials().RegisterMaterialFromDocument(guid, lost);
    ASSERT_NE(material, nullptr);
    m_rs->Materials().RegisterMaterialFromDocument(guid, lost);
    m_rs->Textures().UpdateMaterialTextures(guid, lost);
    EXPECT_EQ(linesOf("emissiveMap"), 1u);
    EXPECT_EQ(linesOf("normalMap"), 1u);
    EXPECT_TRUE(material->IsTextureAwaited("emissiveMap"_sid)) << "the slot must not read as unassigned";

    m_rs->Textures().UpdateMaterialTextures(guid, cleared);
    m_rs->Textures().UpdateMaterialTextures(guid, lost);
    EXPECT_EQ(linesOf("emissiveMap"), 2u) << "the second loss is silent";
    EXPECT_EQ(linesOf("normalMap"), 1u);
}

TEST_F(MaterialBridgeIntegrationTest, UnknownTextureKey_RelapseThroughInspectorApplyWarnsAgain)
{
    const GUID guid = GUID::Generate();
    UnknownKeyWarningCapture warnings(guid);
    MaterialDocument broken{};
    broken.materialName = "InspectorRepairRelapse";
    broken.lightingModel = "StandardPBR";
    broken.surfaceShader = "Surfaces/standard_pbr.glsl";
    broken.textures["baseColorMap"] = "__embedded__:0";

    ASSERT_NE(m_rs->Materials().RegisterMaterialFromDocument(guid, broken), nullptr);
    ASSERT_EQ(warnings.Count(), 1);

    // The editor texture-assign path re-applies the full document too; the
    // repair must prune there as well or the two appliers disagree.
    MaterialDocument repaired = broken;
    repaired.textures.clear();
    repaired.textures["albedoMap"] = "__embedded__:0";
    m_rs->Textures().UpdateMaterialTextures(guid, repaired);
    EXPECT_EQ(warnings.Count(), 1);

    m_rs->Textures().UpdateMaterialTextures(guid, broken);
    EXPECT_EQ(warnings.Count(), 2);
}

TEST_F(MaterialBridgeIntegrationTest, UnknownTextureKey_UpdateMaterialTexturesDegrades)
{
    const GUID guid = GUID::Generate();
    UnknownKeyWarningCapture warnings(guid);
    MaterialDocument doc{};
    doc.materialName = "InspectorApply";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);

    // The editor texture-assign path re-applies the whole document; a bad key
    // with an empty ref drove the setter directly and aborted.
    MaterialDocument edited = doc;
    edited.textures["baseColorMap"] = "";
    m_rs->Textures().UpdateMaterialTextures(guid, edited);

    EXPECT_FALSE(mat->GetTextureBindings().Contains("baseColorMap"_sid))
        << "a skipped key must not leave a phantom binding entry";
    EXPECT_EQ(warnings.Count(), 1);
}

TEST_F(MaterialBridgeIntegrationTest, UnknownTextureKey_DecodeCompleteBindDegrades)
{
    MaterialDocument doc{};
    doc.materialName = "DecodeCompleteShape";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";
    const GUID guid = GUID::Generate();
    Material* mat = m_rs->Materials().RegisterMaterialFromDocument(guid, doc);
    ASSERT_NE(mat, nullptr);
    uint32_t snapshot[kTextureSlotArraySize];
    std::memcpy(snapshot, mat->GetBindlessTextureIndices(), sizeof snapshot);

    TextureDesc td{};
    td.width = 1;
    td.height = 1;
    td.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    td.debugName = "UnknownSlotBind";
    const TextureHandle tex = m_device->CreateTexture(td);
    ASSERT_TRUE(tex.IsValid());

    // The exact call the texture-decode completion makes with a stale or
    // unvalidated slot name. Must be a no-op on the GPU slot table.
    m_rs->Textures().BindMaterialTexture(mat, "baseColorMap"_sid, tex);
    EXPECT_EQ(std::memcmp(snapshot, mat->GetBindlessTextureIndices(), sizeof snapshot), 0)
        << "an unknown slot name must not repaint any bindless slot";

    m_rs->Textures().DiscardTextureDeferred(tex);
    m_rs->Textures().FlushPendingUploads();
}

// ---- A zero deformation envelope: the per-frame snapshot ----
//
// Every reader of one frame (the depth class, the depth recorder's program, the
// census and the deformer lane) reads the snapshot MaterialSystem takes at
// BeginFrame. The pack writes the uniform later in that frame, so it keeps the
// snapshot's zero scale for a material that the frame draws as rigid.

namespace
{
// A position-only modifier that moves a vertex by at most |windStrength.xyz| meters.
constexpr std::string_view kScaledWindModifier = R"(// @deformationEnvelope 1.0 scaledBy=windStrength
vec3 ModifyVertex(vec3 position, InstanceData inst)
{
    return position + Mat.uParams1.xyz * sin(inst.deformationTimeSeconds);
}
)";

constexpr std::string_view kUndeclaredWindModifier = R"(vec3 ModifyVertex(vec3 position, InstanceData inst)
{
    return position + Mat.uParams1.xyz * sin(inst.deformationTimeSeconds);
}
)";

// More frames than the MaterialParams ring has slots, so each slot packs again.
constexpr int kRingFrames = 6;

// Writes a shader source and announces the edit, as the file watcher does.
void WriteShaderSource(const std::filesystem::path& path, std::string_view text)
{
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << text;
    }
    Rendering::NotifyShaderSourcesChanged();
}

uint32_t LegacyLaneOffset(std::string_view name)
{
    for (const LegacyMaterialLane& lane : kLegacyMaterialLanes)
        if (lane.Name == name)
            return LegacyLaneByteOffset(lane);
    return 0;
}
} // namespace

class ZeroEnvelopeSnapshotTest : public MaterialPipelineCompilationTest
{
  protected:
    // What the readers and the pack of the last frame saw for one material.
    struct FrameView
    {
        bool StillClass = false;    // a shared depth class (not MaterialDependent)
        bool SharedDepth = false;   // the depth recorder's program for a cascade
        bool Census = false;        // WorldDrawBuilder's deforming-caster predicate
        bool Motion = false;        // the deformer lane
        bool OwnColorClass = false; // drawn in its own color batch, not a merged class
        Mathematics::Vector3 PackedWind{}; // windStrength.xyz in this frame's packed row
    };

    void SetUp() override
    {
        MaterialPipelineCompilationTest::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;
        if (!m_rs->Textures().IsBindlessEnabled())
            GTEST_SKIP() << "Bindless unavailable: PackMaterialSSBO is gated on it";
        m_dir = TestUtils::MakeUniqueTempDirectory("ge_zero_envelope");
        std::filesystem::create_directories(m_dir);
        m_modifier = m_dir / "scaled_wind.glsl";
        WriteShaderSource(m_modifier, kScaledWindModifier);
        MaterialBuildContext ctx{};
        ctx.AdapterShaderDir = m_shaderDir;
        ctx.CacheRoot = std::filesystem::temp_directory_path() / "ge_test_shader_cache";
        ctx.IncludeDirs = {m_shaderDir};
        ctx.ProjectRoots = {m_dir};
        m_rs->Materials().SetMaterialBuildContext(ctx);
    }

    void TearDown() override
    {
        MaterialPipelineCompilationTest::TearDown();
        std::error_code ec;
        if (!m_dir.empty())
            std::filesystem::remove_all(m_dir, ec);
    }

    MaterialDocument WindDocument(float windX) const
    {
        MaterialDocument doc{};
        doc.materialName = "ScaledWind";
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "Surfaces/standard_pbr.glsl";
        doc.vertexModifier = m_modifier.filename().string();
        doc.properties["windStrength"] = std::vector<float>{windX, 0.0f, 0.0f, 1.0f};
        return doc;
    }

    Material* RegisterWind(float windX)
    {
        Material* mat = m_rs->Materials().RegisterMaterialFromDocument(m_guid, WindDocument(windX));
        if (mat)
        {
            EXPECT_TRUE(HasKeyword(mat->GetVariantKey().materialKeywords, MaterialKeyword::HasVertexMod));
        }
        return mat;
    }

    void WriteWind(Material& mat, float windX, float windY = 0.0f, float windZ = 0.0f)
    {
        const float wind[4] = {windX, windY, windZ, 1.0f};
        mat.SetVector(HashStringId("windStrength"), wind, 4u);
    }

    // One frame in schedule order. `inSchedule` runs where a game system's write
    // lands: after BeginFrame's snapshot and before the pack.
    void RunFrame(const std::function<void()>& inSchedule = {})
    {
        m_rs->BeginWorldDrawFrame();
        m_rs->GetPerFrameWritePool().BeginFrame(m_frame++);
        if (inSchedule)
            inSchedule();
        m_rs->BuildWorldBatchKeys();
        m_rs->Materials().FinalizeFrameBuffers();
    }

    FrameView Observe(const Material& mat)
    {
        FrameView view{};
        MaterialSystem& materials = m_rs->Materials();
        const uint32_t idx = mat.GetGpuSceneMaterialIndex();
        view.StillClass = materials.GetMaterialDepthClass(idx) != MaterialDepthClass::MaterialDependent;
        view.SharedDepth = ChooseDepthHeadPipeline(MaterialKeyword::None, DepthPassType::ShadowCascade,
                                                   /*alphaTest=*/false, MaterialDeformsVertices(mat),
                                                   /*sharedDepthOffered=*/true, /*writesReliefDepth=*/false,
                                                   /*shadesAlongRay=*/false)
                               .UseSharedDepth;
        view.Census = MaterialDeformsVertices(mat);
        view.Motion = materials.SupportsDeformationMotionAt(idx);
        const std::span<const uint32_t> colorClasses = materials.MaterialColorClassSpan();
        view.OwnColorClass = idx < colorClasses.size() && colorClasses[idx] == idx;
        const MaterialSystem::PackedSSBO packed = materials.PackedMaterialParams();
        if (const auto* base = static_cast<const uint8_t*>(m_device->MapBuffer(packed.Buffer)))
        {
            std::memcpy(&view.PackedWind,
                        base + packed.Offset + idx * kMaterialEntryStride + LegacyLaneOffset("windStrength"),
                        sizeof(view.PackedWind));
            m_device->UnmapBuffer(packed.Buffer);
        }
        return view;
    }

    // The readers of one frame agree, and a frame that draws the material as rigid
    // never packs a non-zero scale.
    void ExpectFrameAgrees(const FrameView& view, const std::string& when)
    {
        EXPECT_EQ(view.SharedDepth, view.StillClass) << when;
        EXPECT_EQ(view.Census, !view.StillClass) << when;
        EXPECT_EQ(view.Motion, !view.StillClass) << when;
        EXPECT_EQ(view.OwnColorClass, !view.StillClass) << when << ": a still opaque material merges its color class";
        if (view.StillClass)
        {
            EXPECT_TRUE(view.PackedWind.x == 0.0f && view.PackedWind.y == 0.0f && view.PackedWind.z == 0.0f)
                << when << ": the frame draws the material as rigid and packs windStrength.xyz " << view.PackedWind.x
                << ", " << view.PackedWind.y << ", " << view.PackedWind.z;
        }
    }

    std::filesystem::path m_dir;
    std::filesystem::path m_modifier;
    GUID m_guid = GUID::Generate();
    uint32_t m_frame = 0;
};

// UpdateRuntimeProperty (MaterialInspector.cpp) writes a declared property through
// Material::SetDeclaredPropertyValue and an undeclared one through Material::SetFloat or
// Material::SetVector. This modifier declares no property, so those two calls stand for it.
TEST_F(ZeroEnvelopeSnapshotTest, TheClassFollowsEachPropertyWritePathOnTheNextFrame)
{
    Material* mat = RegisterWind(0.0f);
    ASSERT_NE(mat, nullptr);
    ASSERT_TRUE(mat->GetDeformationEnvelope().Declared) << "the modifier's declaration did not reach the material";

    RunFrame();
    FrameView view = Observe(*mat);
    ExpectFrameAgrees(view, "wind off at registration");
    EXPECT_TRUE(view.StillClass) << "a zero envelope draws like rigid geometry";

    const StringId wind = HashStringId("windStrength");
    AssetManager assets;
    MaterialCompiler compiler(assets);
    const std::pair<std::string, std::function<void(float)>> paths[] = {
        {"SetVector", [&](float x) { WriteWind(*mat, x); }},
        {"SetFloat", [&](float x) { mat->SetFloat(wind, x); }},
        {"PushMaterialDocumentPropertiesToRuntime",
         [&](float x) { compiler.PushMaterialDocumentPropertiesToRuntime(m_guid, WindDocument(x), *m_rs); }},
    };
    for (const auto& [name, write] : paths)
    {
        write(0.5f);
        RunFrame();
        view = Observe(*mat);
        ExpectFrameAgrees(view, name + " to 0.5");
        EXPECT_FALSE(view.StillClass) << name << ": a non-zero scale deforms on the next frame";
        EXPECT_EQ(view.PackedWind.x, 0.5f) << name;

        write(0.0f);
        RunFrame();
        view = Observe(*mat);
        ExpectFrameAgrees(view, name + " to 0");
        EXPECT_TRUE(view.StillClass) << name << ": a zero scale draws as rigid on the next frame";
    }
}

// A game system writes the scale after the snapshot and before the pack. That frame
// keeps the snapshot's class and its zero scale; the next frame moves both.
TEST_F(ZeroEnvelopeSnapshotTest, AWriteInsideTheScheduleMovesClassAndUniformTogether)
{
    Material* mat = RegisterWind(0.0f);
    ASSERT_NE(mat, nullptr);
    for (int i = 0; i < kRingFrames; ++i)
        RunFrame();

    // Every component moves: the held row must zero all three that the verdict reads.
    RunFrame([&] { WriteWind(*mat, 0.5f, 0.25f, 0.125f); });
    FrameView view = Observe(*mat);
    ExpectFrameAgrees(view, "the frame of the write");
    EXPECT_TRUE(view.StillClass) << "the frame keeps the class its readers already read";
    for (int i = 0; i < kRingFrames; ++i)
    {
        RunFrame();
        view = Observe(*mat);
        ExpectFrameAgrees(view, "frame " + std::to_string(i + 1) + " after the write");
        EXPECT_FALSE(view.StillClass);
        EXPECT_TRUE(view.PackedWind.x == 0.5f && view.PackedWind.y == 0.25f && view.PackedWind.z == 0.125f)
            << "each ring slot packs the written scale";
    }

    RunFrame([&] { WriteWind(*mat, 0.0f); });
    view = Observe(*mat);
    ExpectFrameAgrees(view, "the frame of the zero write");
    EXPECT_FALSE(view.StillClass) << "the frame keeps the deforming class; a zero scale is safe in it";
    EXPECT_EQ(view.PackedWind.x, 0.0f);
    RunFrame();
    view = Observe(*mat);
    ExpectFrameAgrees(view, "the frame after the zero write");
    EXPECT_TRUE(view.StillClass);
}

// The snapshot costs one epoch compare on a frame with no material write: BeginFrame
// walks the property-scaled list only when some material's content moved.
TEST_F(ZeroEnvelopeSnapshotTest, AFrameWithNoMaterialWriteDoesNotWalkTheList)
{
    Material* mat = RegisterWind(0.0f);
    ASSERT_NE(mat, nullptr);
    MaterialDocument plainDoc{};
    plainDoc.materialName = "Plain";
    plainDoc.lightingModel = "StandardPBR";
    plainDoc.surfaceShader = "Surfaces/standard_pbr.glsl";
    Material* plain = m_rs->Materials().RegisterMaterialFromDocument(GUID::Generate(), plainDoc);
    ASSERT_NE(plain, nullptr);
    for (int i = 0; i < kRingFrames; ++i)
        RunFrame();

    const MaterialSystem& materials = m_rs->Materials();
    const uint64_t walks = materials.GetPropertyScaledEnvelopeWalkCount();
    for (int i = 0; i < kRingFrames; ++i)
        RunFrame();
    EXPECT_EQ(materials.GetPropertyScaledEnvelopeWalkCount(), walks) << "an idle frame walked the list";

    plain->SetFloat(HashStringId("roughness"), 0.37f);
    RunFrame();
    RunFrame();
    EXPECT_EQ(materials.GetPropertyScaledEnvelopeWalkCount(), walks + 1u) << "one write walks the list once";
}

// A modifier edit that adds the declaration installs the envelope through the
// recompile, not through a registration, and the snapshot follows that install.
TEST_F(ZeroEnvelopeSnapshotTest, AnEnvelopeAddedByAModifierEditReclassifies)
{
    WriteShaderSource(m_modifier, kUndeclaredWindModifier);
    Material* mat = RegisterWind(0.0f);
    ASSERT_NE(mat, nullptr);
    ASSERT_FALSE(mat->GetDeformationEnvelope().Declared);
    RunFrame();
    EXPECT_FALSE(Observe(*mat).StillClass) << "an undeclared modifier deforms";

    WriteShaderSource(m_modifier, kScaledWindModifier);
    m_rs->Materials().NotifyShaderSourceEdited(m_modifier);
    for (int i = 0; i < kRingFrames && !mat->GetDeformationEnvelope().Declared; ++i)
        RunFrame();
    ASSERT_TRUE(mat->GetDeformationEnvelope().Declared) << "the edit did not reach the material";
    RunFrame();
    const FrameView view = Observe(*mat);
    ExpectFrameAgrees(view, "after the edit");
    EXPECT_TRUE(view.StillClass) << "the snapshot must follow an envelope that a recompile installed";
}

// ---- A shader graph with a vertex sink is in the deformer lane ----
//
// A graph surface that emits ModifyVertex is its own vertex modifier: its key takes the simple
// form, so every reader of the key (the depth class, the deformer lane, the deforming batch keys)
// treats it as the same modifier written by hand.

namespace
{
// A materialized graph surface with a vertex sink, as SgGraphCompiler writes one.
constexpr std::string_view kGraphWindSurface = R"(// @sg-graph     GraphWind
// @sg-version   1
// @sg-stage     both
// @sg-lighting  StandardPBR
// @sg-materialized true
// @sg-variant   HAS_VERTEX_MODIFIER
//
#ifndef GE_STAGE_VERTEX
SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    return DefaultSurfaceOutput();
}
#endif // !GE_STAGE_VERTEX

#ifdef GE_STAGE_VERTEX
vec3 ModifyVertex(vec3 position, InstanceData inst)
{
    return position + vec3(0.1 * sin(inst.deformationTimeSeconds), 0.0, 0.0);
}
#endif // GE_STAGE_VERTEX
)";
} // namespace

TEST_F(MaterialPipelineCompilationTest, AGraphWithAVertexSinkIsInTheDeformerLane)
{
    const std::filesystem::path root = TestUtils::MakeUniqueTempDirectory("ge_graph_wind");
    WriteShaderSource(root / "graph_wind_built.glsl", kGraphWindSurface);
    MaterialBuildContext buildContext{};
    buildContext.AdapterShaderDir = m_shaderDir;
    buildContext.CacheRoot = std::filesystem::temp_directory_path() / "ge_test_shader_cache";
    buildContext.IncludeDirs = {m_shaderDir};
    buildContext.ProjectRoots = {root};
    MaterialSystem& materials = m_rs->Materials();
    materials.SetMaterialBuildContext(buildContext);

    MaterialDocument doc{};
    doc.materialName = "GraphWind";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "graph_wind_built.glsl";
    Material* mat = materials.RegisterMaterialFromDocument(GUID::Generate(), doc);
    ASSERT_NE(mat, nullptr);
    EXPECT_TRUE(mat->GetGraphicsPipelineId().IsValid()) << "the graph surface did not compile";
    EXPECT_TRUE(HasKeyword(mat->GetVariantKey().materialKeywords, MaterialKeyword::HasVertexMod))
        << "the graph's vertex sink did not reach the variant key";
    const uint32_t materialIndex = mat->GetGpuSceneMaterialIndex();
    EXPECT_EQ(materials.GetMaterialDepthClass(materialIndex), MaterialDepthClass::MaterialDependent)
        << "a shared depth program would draw the mesh without the graph's offset";
    EXPECT_TRUE(materials.SupportsDeformationMotionAt(materialIndex)) << "the graph material is not in the deformer lane";

    Mesh mesh{};
    mesh.Name = "GraphWindTriangle";
    Vertex v0{}, v1{}, v2{};
    v0.Position[1] = 1.0f;
    v1.Position[0] = -1.0f;
    v1.Position[1] = -1.0f;
    v2.Position[0] = 1.0f;
    v2.Position[1] = -1.0f;
    v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
    mesh.Vertices = {v0, v1, v2};
    mesh.Indices = {0, 1, 2};
    constexpr Rendering::ViewId kView = 11u;
    WorldSubmissionRecord rec{};
    rec.viewId = kView;
    rec.meshHandle = m_rs->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, mesh);
    rec.material = mat;
    WorldDrawBuilder builder(nullptr);
    builder.BeginFrame();
    builder.Submit(std::span<const WorldSubmissionRecord>(&rec, 1u));
    builder.BuildBatchKeys(m_rs->GetMeshGPURegistry(), /*materialColorClass=*/{}, /*drawnStateGeneration=*/1u);
    const std::span<const WorldDrawBuilder::BatchKey> deforming = builder.GetBatchKeys(kView, WorldDrawBuilder::KeySpan::Deforming);
    ASSERT_EQ(deforming.size(), 1u) << "the motion pass draws no key of the graph material";
    EXPECT_EQ(deforming[0].material, mat);

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

namespace
{

bool SpirvContainsSymbol(const std::vector<uint8_t>& stageBytes, std::string_view symbol)
{
    return std::search(stageBytes.begin(), stageBytes.end(), symbol.begin(), symbol.end()) != stageBytes.end();
}

std::string ReadTextFile(const std::filesystem::path& filePath)
{
    std::ifstream input(filePath);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

void ExpectUnguardedInclude(std::string_view materializedText,
                            std::string_view relativeInclude,
                            std::string_view contextLabel)
{
    const std::string directive = "#include \"" + std::string(relativeInclude) + "\"";
    EXPECT_NE(materializedText.find(directive + "\n"), std::string::npos) << contextLabel << ":\n" << materializedText;
    EXPECT_EQ(materializedText.find("#ifdef GE_STAGE_VERTEX\n" + directive), std::string::npos)
        << contextLabel << ":\n"
        << materializedText;
    EXPECT_EQ(materializedText.find("#ifndef GE_STAGE_VERTEX\n" + directive), std::string::npos)
        << contextLabel << ":\n"
        << materializedText;
}

MaterialBuildResult MaterializeAndBuildShaderGraph(const std::filesystem::path& projectRoot,
                                                   const std::filesystem::path& shaderDir,
                                                   const std::string& debugName,
                                                   std::string_view graphSource,
                                                   MaterialKeyword pipelineKeywords,
                                                   std::string* outMaterializedText = nullptr)
{
    const std::filesystem::path graphPath = projectRoot / (debugName + ".glsl");
    const std::filesystem::path materialPath = projectRoot / (debugName + ".material");
    {
        std::ofstream output(graphPath, std::ios::binary);
        output << graphSource;
    }

    MaterialBuildContext buildContext{};
    buildContext.AdapterShaderDir = shaderDir;
    buildContext.CacheRoot = projectRoot / ".Cache" / "Shaders";
    buildContext.IncludeDirs = {shaderDir};
    buildContext.ProjectRoots = {projectRoot};
    buildContext.AssetSourceRoots = {{"project", projectRoot}};

    MaterialDocument document{};
    document.materialName = debugName;
    document.lightingModel = "StandardPBR";
    document.surfaceShader = graphPath.filename().string();

    std::vector<std::string> prepareErrors;
    if (!PrepareMaterialDocumentForShaderPackage(document, materialPath, buildContext, prepareErrors))
    {
        MaterialBuildResult failed{};
        failed.errors = std::move(prepareErrors);
        return failed;
    }

    if (outMaterializedText != nullptr)
        *outMaterializedText = ReadTextFile(document.surfaceShader);

    return BuildMaterialToShaderPackage(document, materialPath, debugName, buildContext, ShaderSourceKind::SpirV,
                                        pipelineKeywords);
}

} // namespace

TEST(ShaderGraphStageCompile, BillboardGraphGuardsIncludeToVertexAndCompilesBothStagesAcrossVariants)
{
    const std::filesystem::path shaderDir = GameEngine::TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::is_directory(shaderDir)) << shaderDir.string();
    const TestUtils::ScopedTempDir projectDir(TestUtils::MakeUniqueTempDirectory("ge_sg_billboard"));

    constexpr std::string_view kBillboardGraph = R"(// @sg-graph     BillboardQuad
// @sg-version   1
// @sg-stage     both
// @sg-lighting  StandardPBR
// @sg-node      color_node  type=ColorConstant  pos=(0,0)    r=0.8 g=0.4 b=0.2
// @sg-node      billboard   type=Billboard      pos=(0,120)
// @sg-node      surface_out type=SurfaceOutput  pos=(240,0)
// @sg-node      vertex_out  type=VertexOutput   pos=(240,120)
// @sg-edge      color_node.value -> surface_out.BaseColor
// @sg-edge      billboard.out -> vertex_out.PositionOffset
)";

    constexpr std::array<MaterialKeyword, 5> kVariants = {
        MaterialKeyword::None,
        MaterialKeyword::Instanced,
        MaterialKeyword::Instanced | MaterialKeyword::ForwardPlus,
        MaterialKeyword::Instanced | MaterialKeyword::DepthOnlyFragment,
        MaterialKeyword::Instanced | MaterialKeyword::MotionVectors,
    };

    std::string materializedText;
    for (const MaterialKeyword variantKeywords : kVariants)
    {
        const MaterialBuildResult buildResult = MaterializeAndBuildShaderGraph(
            projectDir.Path(), shaderDir, "BillboardQuad", kBillboardGraph, variantKeywords, &materializedText);
        ASSERT_TRUE(buildResult.success) << "variant=" << static_cast<uint64_t>(variantKeywords) << "\n"
                                         << GameEngine::Join(buildResult.errors, "\n");
        ASSERT_NE(buildResult.package, nullptr);
        ASSERT_TRUE(buildResult.package->stageBytes.count("vs"));
        ASSERT_TRUE(buildResult.package->stageBytes.count("fs"));

        const std::vector<uint8_t>& vertexBytes = buildResult.package->stageBytes.at("vs");
        const std::vector<uint8_t>& fragmentBytes = buildResult.package->stageBytes.at("fs");
        ASSERT_FALSE(vertexBytes.empty());
        ASSERT_FALSE(fragmentBytes.empty());
        EXPECT_TRUE(SpirvContainsSymbol(vertexBytes, "ModifyVertex"));
        EXPECT_TRUE(SpirvContainsSymbol(vertexBytes, "SG_Billboard"));
        EXPECT_FALSE(SpirvContainsSymbol(fragmentBytes, "SG_Billboard"));
    }

    EXPECT_NE(materializedText.find("#ifdef GE_STAGE_VERTEX\n#include \"Motion/Billboard.glsl\"\n#endif"),
              std::string::npos)
        << materializedText;
    ExpectUnguardedInclude(materializedText, "Input/Constants.glsl", "BillboardQuad");
}

TEST(ShaderGraphStageCompile, EveryStageTaggedNodeCompilesBothStagesAlongsideAVertexModifier)
{
    const std::filesystem::path shaderDir = GameEngine::TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::is_directory(shaderDir)) << shaderDir.string();
    const TestUtils::ScopedTempDir projectDir(TestUtils::MakeUniqueTempDirectory("ge_sg_stage_nodes"));

    struct StageNodeCase
    {
        const char* Name;
        const char* GraphSource;
        const char* ExpectedIncludeBlock;
    };

    constexpr std::array<StageNodeCase, 14> kCases = {{
        {"Billboard",
         "// @sg-graph     CaseBillboard\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=Billboard     pos=(0,0)\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)\n"
         "// @sg-edge      target.out -> vertex_out.PositionOffset\n",
         "#ifdef GE_STAGE_VERTEX\n#include \"Motion/Billboard.glsl\"\n#endif"},
        {"DDX",
         "// @sg-graph     CaseDDX\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=DDX           pos=(0,0) value=0.5\n"
         "// @sg-node      offset      type=FloatConstant pos=(0,120) value=0.1\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)\n"
         "// @sg-edge      target.result -> surface_out.BaseColor\n"
         "// @sg-edge      offset.value -> vertex_out.PositionOffset\n",
         "#ifndef GE_STAGE_VERTEX\n#include \"Math/Derivative.glsl\"\n#endif"},
        {"DDY",
         "// @sg-graph     CaseDDY\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=DDY           pos=(0,0) value=0.5\n"
         "// @sg-node      offset      type=FloatConstant pos=(0,120) value=0.1\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)\n"
         "// @sg-edge      target.result -> surface_out.BaseColor\n"
         "// @sg-edge      offset.value -> vertex_out.PositionOffset\n",
         "#ifndef GE_STAGE_VERTEX\n#include \"Math/Derivative.glsl\"\n#endif"},
        {"FWidth",
         "// @sg-graph     CaseFWidth\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=FWidth        pos=(0,0) value=0.5\n"
         "// @sg-node      offset      type=FloatConstant pos=(0,120) value=0.1\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)\n"
         "// @sg-edge      target.result -> surface_out.BaseColor\n"
         "// @sg-edge      offset.value -> vertex_out.PositionOffset\n",
         "#ifndef GE_STAGE_VERTEX\n#include \"Math/Derivative.glsl\"\n#endif"},
        {"SampleTexture2D",
         "// @sg-graph     CaseSampleTexture2D\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=SampleTexture2D pos=(0,0) tex=albedoMap\n"
         "// @sg-node      offset      type=FloatConstant   pos=(0,120) value=0.1\n"
         "// @sg-node      surface_out type=SurfaceOutput   pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput    pos=(240,120)\n"
         "// @sg-edge      target.rgb -> surface_out.BaseColor\n"
         "// @sg-edge      offset.value -> vertex_out.PositionOffset\n",
         "#ifndef GE_STAGE_VERTEX\n#include \"Sampling/Texture.glsl\"\n#endif"},
        {"SampleTextureArray",
         "// @sg-graph     CaseSampleTextureArray\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=SampleTextureArray pos=(0,0)\n"
         "// @sg-node      offset      type=FloatConstant      pos=(0,120) value=0.1\n"
         "// @sg-node      surface_out type=SurfaceOutput      pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput       pos=(240,120)\n"
         "// @sg-edge      offset.value -> vertex_out.PositionOffset\n",
         "#ifndef GE_STAGE_VERTEX\n#include \"Sampling/Texture.glsl\"\n#endif"},
        {"SampleCubemap",
         "// @sg-graph     CaseSampleCubemap\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=SampleCubemap pos=(0,0)\n"
         "// @sg-node      offset      type=FloatConstant pos=(0,120) value=0.1\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)\n"
         "// @sg-edge      offset.value -> vertex_out.PositionOffset\n",
         "#ifndef GE_STAGE_VERTEX\n#include \"Sampling/Texture.glsl\"\n#endif"},
        {"TriplanarSample",
         "// @sg-graph     CaseTriplanarSample\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=TriplanarSample pos=(0,0) tex=albedoMap\n"
         "// @sg-node      offset      type=FloatConstant   pos=(0,120) value=0.1\n"
         "// @sg-node      surface_out type=SurfaceOutput   pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput    pos=(240,120)\n"
         "// @sg-edge      target.rgb -> surface_out.BaseColor\n"
         "// @sg-edge      offset.value -> vertex_out.PositionOffset\n",
         "#ifndef GE_STAGE_VERTEX\n#include \"Sampling/Texture.glsl\"\n#endif"},
        {"CurveTexture",
         "// @sg-graph     CaseCurveTexture\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=CurveTexture  pos=(0,0) tex=albedoMap\n"
         "// @sg-node      offset      type=FloatConstant pos=(0,120) value=0.1\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)\n"
         "// @sg-edge      target.result -> surface_out.BaseColor\n"
         "// @sg-edge      offset.value -> vertex_out.PositionOffset\n",
         "#ifndef GE_STAGE_VERTEX\n#include \"Sampling/Texture.glsl\"\n#endif"},
        {"Fresnel",
         "// @sg-graph     CaseFresnel\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=Fresnel       pos=(0,0)\n"
         "// @sg-node      offset      type=FloatConstant pos=(0,120) value=0.1\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)\n"
         "// @sg-edge      target.result -> surface_out.BaseColor\n"
         "// @sg-edge      offset.value -> vertex_out.PositionOffset\n",
         "#include \"Utility/Nodes.glsl\"\n"},
        {"DistanceFade",
         "// @sg-graph     CaseDistanceFade\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=DistanceFade  pos=(0,0)\n"
         "// @sg-node      offset      type=FloatConstant pos=(0,120) value=0.1\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)\n"
         "// @sg-edge      target.result -> surface_out.BaseColor\n"
         "// @sg-edge      offset.value -> vertex_out.PositionOffset\n",
         "#include \"Utility/Nodes.glsl\"\n"},
        {"ProximityFade",
         "// @sg-graph     CaseProximityFade\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=ProximityFade pos=(0,0)\n"
         "// @sg-node      offset      type=FloatConstant pos=(0,120) value=0.1\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)\n"
         "// @sg-edge      target.result -> surface_out.BaseColor\n"
         "// @sg-edge      offset.value -> vertex_out.PositionOffset\n",
         "#include \"Utility/Nodes.glsl\"\n"},
        {"WindSway",
         "// @sg-graph     CaseWindSway\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=WindSway      pos=(0,0)\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)\n"
         "// @sg-edge      target.offset -> surface_out.BaseColor\n"
         "// @sg-edge      target.offset -> vertex_out.PositionOffset\n",
         "#include \"Motion/Wind.glsl\"\n"},
        {"SampleTexture2DLOD",
         "// @sg-graph     CaseSampleTexture2DLOD\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      target      type=SampleTexture2DLOD pos=(0,0) tex=albedoMap\n"
         "// @sg-node      offset      type=FloatConstant      pos=(0,120) value=0.1\n"
         "// @sg-node      surface_out type=SurfaceOutput      pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput       pos=(240,120)\n"
         "// @sg-edge      target.rgb -> surface_out.BaseColor\n"
         "// @sg-edge      offset.value -> vertex_out.PositionOffset\n",
         "#include \"Sampling/Texture.glsl\"\n"},
    }};

    for (const StageNodeCase& nodeCase : kCases)
    {
        std::string materializedText;
        const MaterialBuildResult buildResult =
            MaterializeAndBuildShaderGraph(projectDir.Path(), shaderDir, std::string("Stage_") + nodeCase.Name,
                                           nodeCase.GraphSource, MaterialKeyword::Instanced, &materializedText);
        EXPECT_TRUE(buildResult.success) << nodeCase.Name << ":\n" << GameEngine::Join(buildResult.errors, "\n");
        constexpr std::string_view kIncludePrefix = "#include \"";
        const std::string_view expectedBlock(nodeCase.ExpectedIncludeBlock);
        if (expectedBlock.starts_with(kIncludePrefix))
        {
            const std::size_t closeQuote = expectedBlock.find('"', kIncludePrefix.size());
            ASSERT_NE(closeQuote, std::string_view::npos) << nodeCase.Name;
            ExpectUnguardedInclude(
                materializedText, expectedBlock.substr(kIncludePrefix.size(), closeQuote - kIncludePrefix.size()),
                nodeCase.Name);
        }
        else
        {
            EXPECT_NE(materializedText.find(expectedBlock), std::string::npos)
                << nodeCase.Name << ":\n"
                << materializedText;
        }
        if (buildResult.package != nullptr)
        {
            EXPECT_FALSE(buildResult.package->stageBytes.at("vs").empty()) << nodeCase.Name;
            EXPECT_FALSE(buildResult.package->stageBytes.at("fs").empty()) << nodeCase.Name;
        }
    }
}

TEST(ShaderGraphStageCompile, MixedStageNodeFileStaysAvailableInBothStagesRegardlessOfNodeOrder)
{
    const std::filesystem::path shaderDir = GameEngine::TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::is_directory(shaderDir)) << shaderDir.string();
    const TestUtils::ScopedTempDir projectDir(TestUtils::MakeUniqueTempDirectory("ge_sg_mixed_stage"));

    struct MixedOrderCase
    {
        const char* Name;
        const char* GraphSource;
        const char* IncludePath;
        const char* VertexSymbol;
        const char* FragmentSymbol;
    };

    constexpr std::array<MixedOrderCase, 2> kMixedCases = {{
        {"MixedSamplingFragmentFirst",
         "// @sg-graph     MixedSamplingFragmentFirst\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      sample_tex  type=SampleTexture2D  pos=(0,0) tex=albedoMap\n"
         "// @sg-node      weights     type=TriplanarWeights pos=(0,120)\n"
         "// @sg-node      surface_out type=SurfaceOutput    pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput     pos=(240,120)\n"
         "// @sg-edge      sample_tex.rgb -> surface_out.BaseColor\n"
         "// @sg-edge      weights.result -> vertex_out.PositionOffset\n",
         "Sampling/Texture.glsl",
         "SG_TriplanarWeights",
         "SG_SampleTexture2D"},
        {"MixedSamplingAnyFirst",
         "// @sg-graph     MixedSamplingAnyFirst\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      weights     type=TriplanarWeights pos=(0,0)\n"
         "// @sg-node      sample_tex  type=SampleTexture2D  pos=(0,120) tex=albedoMap\n"
         "// @sg-node      surface_out type=SurfaceOutput    pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput     pos=(240,120)\n"
         "// @sg-edge      sample_tex.rgb -> surface_out.BaseColor\n"
         "// @sg-edge      weights.result -> vertex_out.PositionOffset\n",
         "Sampling/Texture.glsl",
         "SG_TriplanarWeights",
         "SG_SampleTexture2D"},
    }};

    for (const MixedOrderCase& orderCase : kMixedCases)
    {
        std::string materializedText;
        const MaterialBuildResult buildResult = MaterializeAndBuildShaderGraph(
            projectDir.Path(), shaderDir, orderCase.Name, orderCase.GraphSource, MaterialKeyword::Instanced,
            &materializedText);
        ASSERT_TRUE(buildResult.success) << orderCase.Name << ":\n" << GameEngine::Join(buildResult.errors, "\n");
        ExpectUnguardedInclude(materializedText, orderCase.IncludePath, orderCase.Name);
        EXPECT_TRUE(SpirvContainsSymbol(buildResult.package->stageBytes.at("vs"), orderCase.VertexSymbol))
            << orderCase.Name;
        EXPECT_TRUE(SpirvContainsSymbol(buildResult.package->stageBytes.at("fs"), orderCase.FragmentSymbol))
            << orderCase.Name;
    }
}

TEST(ShaderGraphStageCompile, UnwiredStageOnlyNodesDoNotBreakOppositeStageCompile)
{
    const std::filesystem::path shaderDir = GameEngine::TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::is_directory(shaderDir)) << shaderDir.string();
    const TestUtils::ScopedTempDir projectDir(TestUtils::MakeUniqueTempDirectory("ge_sg_unwired_stage"));

    constexpr std::string_view kUnwiredBillboardGraph = R"(// @sg-graph     UnwiredBillboard
// @sg-version   1
// @sg-stage     surface
// @sg-lighting  StandardPBR
// @sg-node      billboard   type=Billboard     pos=(0,0)
// @sg-node      surface_out type=SurfaceOutput pos=(240,0)
)";

    const MaterialBuildResult billboardResult = MaterializeAndBuildShaderGraph(
        projectDir.Path(), shaderDir, "UnwiredBillboard", kUnwiredBillboardGraph, MaterialKeyword::Instanced);
    ASSERT_TRUE(billboardResult.success) << GameEngine::Join(billboardResult.errors, "\n");

    constexpr std::string_view kUnwiredDerivativeGraph = R"(// @sg-graph     UnwiredDerivative
// @sg-version   1
// @sg-stage     both
// @sg-lighting  StandardPBR
// @sg-node      ddx_node    type=DDX           pos=(0,0)
// @sg-node      offset      type=FloatConstant pos=(0,120) value=0.1
// @sg-node      surface_out type=SurfaceOutput pos=(240,0)
// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)
// @sg-edge      offset.value -> vertex_out.PositionOffset
)";

    const MaterialBuildResult derivativeResult = MaterializeAndBuildShaderGraph(
        projectDir.Path(), shaderDir, "UnwiredDerivative", kUnwiredDerivativeGraph, MaterialKeyword::Instanced);
    ASSERT_TRUE(derivativeResult.success) << GameEngine::Join(derivativeResult.errors, "\n");
}

TEST(ShaderGraphStageCompile, PlainMathUtilityNodesCompileWhenWiredOnlyIntoVertexStage)
{
    const std::filesystem::path shaderDir = GameEngine::TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::is_directory(shaderDir)) << shaderDir.string();
    const TestUtils::ScopedTempDir projectDir(TestUtils::MakeUniqueTempDirectory("ge_sg_vertex_utility"));

    struct VertexUtilityCase
    {
        const char* Name;
        const char* GraphSource;
        const char* ExpectedVertexSymbol;
    };

    constexpr std::array<VertexUtilityCase, 3> kUtilityCases = {{
        {"VertexOnlyFresnel",
         "// @sg-graph     VertexOnlyFresnel\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      engine_in   type=EngineInput   pos=(0,0)\n"
         "// @sg-node      fresnel     type=Fresnel       pos=(120,0) power=4.0\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(300,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(300,120)\n"
         "// @sg-edge      engine_in.Normal -> fresnel.normal\n"
         "// @sg-edge      engine_in.ViewVector -> fresnel.view\n"
         "// @sg-edge      fresnel.result -> vertex_out.PositionOffset\n",
         "SG_Fresnel"},
        {"VertexOnlyDistanceFade",
         "// @sg-graph     VertexOnlyDistanceFade\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      fade        type=DistanceFade  pos=(0,0) start=1.0 end=10.0 linearDepth=5.0\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)\n"
         "// @sg-edge      fade.result -> vertex_out.PositionOffset\n",
         "SG_DistanceFade"},
        {"VertexOnlyProximityFade",
         "// @sg-graph     VertexOnlyProximityFade\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      fade        type=ProximityFade pos=(0,0) distance=2.0 linearDepth=1.0\n"
         "// @sg-node      surface_out type=SurfaceOutput pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput  pos=(240,120)\n"
         "// @sg-edge      fade.result -> vertex_out.PositionOffset\n",
         "SG_ProximityFade"},
    }};

    for (const VertexUtilityCase& utilityCase : kUtilityCases)
    {
        std::string materializedText;
        const MaterialBuildResult buildResult = MaterializeAndBuildShaderGraph(
            projectDir.Path(), shaderDir, utilityCase.Name, utilityCase.GraphSource, MaterialKeyword::Instanced,
            &materializedText);
        EXPECT_TRUE(buildResult.success) << utilityCase.Name << ":\n" << GameEngine::Join(buildResult.errors, "\n");
        ExpectUnguardedInclude(materializedText, "Utility/Nodes.glsl", utilityCase.Name);
        if (buildResult.package != nullptr)
        {
            const std::vector<uint8_t>& vertexBytes = buildResult.package->stageBytes.at("vs");
            const std::vector<uint8_t>& fragmentBytes = buildResult.package->stageBytes.at("fs");
            EXPECT_FALSE(vertexBytes.empty()) << utilityCase.Name;
            EXPECT_FALSE(fragmentBytes.empty()) << utilityCase.Name;
            EXPECT_TRUE(SpirvContainsSymbol(vertexBytes, utilityCase.ExpectedVertexSymbol)) << utilityCase.Name;
        }
    }
}

TEST(ShaderGraphStageCompile, FragmentOnlySamplingNodesFailInVertexStageEvenWhenTextureIncludeIsUnguarded)
{
    const std::filesystem::path shaderDir = GameEngine::TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(std::filesystem::is_directory(shaderDir)) << shaderDir.string();
    const TestUtils::ScopedTempDir projectDir(TestUtils::MakeUniqueTempDirectory("ge_sg_vertex_sampling"));

    struct VertexSamplingCase
    {
        const char* Name;
        const char* GraphSource;
        const char* ExpectedUndeclaredSlot;
    };

    // Each graph keeps an unwired TriplanarWeights node so Sampling/Texture.glsl enters the vertex stage unguarded.
    constexpr std::array<VertexSamplingCase, 5> kSamplingCases = {{
        {"SampleTexture2DInVertex",
         "// @sg-graph     SampleTexture2DInVertex\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      keep_any    type=TriplanarWeights pos=(0,120)\n"
         "// @sg-node      sample_node type=SampleTexture2D  pos=(0,0) tex=albedoMap\n"
         "// @sg-node      surface_out type=SurfaceOutput    pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput     pos=(240,120)\n"
         "// @sg-edge      sample_node.rgb -> vertex_out.PositionOffset\n",
         "albedoMap"},
        {"SampleTextureArrayInVertex",
         "// @sg-graph     SampleTextureArrayInVertex\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      keep_any    type=TriplanarWeights   pos=(0,120)\n"
         "// @sg-node      sample_node type=SampleTextureArray pos=(0,0)\n"
         "// @sg-node      surface_out type=SurfaceOutput      pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput       pos=(240,120)\n"
         "// @sg-edge      sample_node.result -> vertex_out.PositionOffset\n",
         "textureArrayMap"},
        {"SampleCubemapInVertex",
         "// @sg-graph     SampleCubemapInVertex\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      keep_any    type=TriplanarWeights pos=(0,120)\n"
         "// @sg-node      sample_node type=SampleCubemap    pos=(0,0)\n"
         "// @sg-node      surface_out type=SurfaceOutput    pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput     pos=(240,120)\n"
         "// @sg-edge      sample_node.result -> vertex_out.PositionOffset\n",
         "cubemap"},
        {"TriplanarSampleInVertex",
         "// @sg-graph     TriplanarSampleInVertex\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      keep_any    type=TriplanarWeights pos=(0,120)\n"
         "// @sg-node      sample_node type=TriplanarSample  pos=(0,0) tex=albedoMap\n"
         "// @sg-node      surface_out type=SurfaceOutput    pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput     pos=(240,120)\n"
         "// @sg-edge      sample_node.rgb -> vertex_out.PositionOffset\n",
         "albedoMap"},
        {"CurveTextureInVertex",
         "// @sg-graph     CurveTextureInVertex\n"
         "// @sg-version   1\n"
         "// @sg-stage     both\n"
         "// @sg-lighting  StandardPBR\n"
         "// @sg-node      keep_any    type=TriplanarWeights pos=(0,120)\n"
         "// @sg-node      sample_node type=CurveTexture     pos=(0,0) tex=albedoMap\n"
         "// @sg-node      surface_out type=SurfaceOutput    pos=(240,0)\n"
         "// @sg-node      vertex_out  type=VertexOutput     pos=(240,120)\n"
         "// @sg-edge      sample_node.result -> vertex_out.PositionOffset\n",
         "albedoMap"},
    }};

    for (const VertexSamplingCase& samplingCase : kSamplingCases)
    {
        std::string materializedText;
        const MaterialBuildResult buildResult = MaterializeAndBuildShaderGraph(
            projectDir.Path(), shaderDir, samplingCase.Name, samplingCase.GraphSource, MaterialKeyword::Instanced,
            &materializedText);
        ExpectUnguardedInclude(materializedText, "Sampling/Texture.glsl", samplingCase.Name);
        EXPECT_FALSE(buildResult.success) << samplingCase.Name;
        const std::string joinedErrors = GameEngine::Join(buildResult.errors, "\n");
        EXPECT_NE(joinedErrors.find("Compile failed (vs)"), std::string::npos) << samplingCase.Name << ":\n"
                                                                               << joinedErrors;
        EXPECT_NE(joinedErrors.find(samplingCase.ExpectedUndeclaredSlot), std::string::npos)
            << samplingCase.Name << ":\n"
            << joinedErrors;
    }
}
