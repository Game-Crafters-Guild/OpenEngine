// The forward fragment adapter is compiled once per keyword set the pipeline
// asks for, and the pipeline's keyword sets come from shipped rendergraph JSON.
// Nothing else forces the cross product to exist: a combination no shipped graph
// happened to request could sit uncompilable in the tree indefinitely, and the
// first symptom is a material that fails to build at draw time on whichever
// pipeline the user switched to.
//
// These tests compile the adapter through the real compose + shaderc path for
// every lighting-model x Forward+ x Shadows combination the world pass can
// request, plus the exact set the shipped ForwardPlus_DebugOverlay world pass
// declares — with a companion test that keeps that hand-mirrored set honest
// against the graph on disk.

#include <gtest/gtest.h>

#include "Rendering/Core/Device.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/ShaderGraph/SgGraphCompiler.h"
#include "Rendering/ShaderGraph/SgGraphFileIO.h"
#include "Rendering/ShaderGraph/SgPseudoNodes.h"
#include "Source/Materials/Shader/ShaderSourceCache.h"
#include "Source/Materials/Shader/SpirvInstructions.h"
#include "StagedTestPaths.h"
#include "TestUtils.h"
#include "Types/PathUtils.h"

#if defined(RENDERING_HAS_METAL)
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "Source/Metal/MetalShaderTranslator.h"

#include <Foundation/Foundation.hpp>
#include <Metal/Metal.hpp>
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{
namespace fs = std::filesystem;

// The world draw ORs Instanced onto whatever the pass node declares (entity
// batches always need indirect vertex fetch — RenderServicesWorldPass.cpp), so
// every set below carries it.
constexpr MaterialKeyword kWorldDrawBase = MaterialKeyword::Instanced;

// Engine/Assets/RenderPipelines/ForwardPlus_DebugOverlay.rendergraph, "World" pass:
// keywords ["ForwardPlus"] — no Shadows, no IBL. Mirrored by hand because
// ParseWorldPassKeywords lives in the Engine layer, above this module;
// DebugOverlayGraphStillDeclaresTheMirroredKeywords pins the mirror.
constexpr MaterialKeyword kDebugOverlayWorldPass =
    kWorldDrawBase | MaterialKeyword::ForwardPlus;

fs::path MakeTempCacheRoot()
{
    static std::atomic<uint32_t> counter{0};
    return fs::temp_directory_path() /
           ("ge_fwd_variant_" +
            std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "_" +
            std::to_string(counter.fetch_add(1)));
}

// A stock material on the engine's built-in surface shader: an empty
// surfaceShader makes the composer substitute Surfaces/standard_surface.glsl,
// which is what an ordinary scene material compiles as.
MaterialBuildResult BuildStockMaterial(const std::string& lightingModel, MaterialKeyword keywords,
                                       const std::string& surfaceShader = {}, bool heightMapped = false)
{
    MaterialDocument doc{};
    doc.materialName = "ForwardAdapterVariantProbe";
    doc.lightingModel = lightingModel;
    doc.surfaceShader = surfaceShader;
    if (heightMapped)
        doc.textures["heightMap"] = "__embedded__:0";

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    ctx.CacheRoot = MakeTempCacheRoot();

    // A height-mapped probe lives beside its cache: from the staged engine Materials folder,
    // Surfaces/standard_pbr.glsl resolves to that folder's own copy (Assets/Materials/Surfaces), which
    // declares no heightMap, so the binding would never derive Parallax.
    const fs::path materialPath = heightMapped ? ctx.CacheRoot / "ForwardAdapterVariantProbe.material"
                                               : TestPaths::StagedEngineAssetsDir() / "Materials" /
                                                     "ForwardAdapterVariantProbe.material";
    auto result = BuildMaterialToShaderPackage(doc, materialPath,
                                               "ForwardAdapterVariantProbe", ctx, ShaderSourceKind::SpirV, keywords);
    std::error_code ec;
    fs::remove_all(ctx.CacheRoot, ec);
    return result;
}

#define SKIP_WITHOUT_SHADERC(result)                                     \
    do                                                                   \
    {                                                                    \
        for (const auto& e : (result).errors)                            \
            if (e.find("shaderc is not available") != std::string::npos) \
                GTEST_SKIP() << "shaderc not built into this target";    \
    } while (0)

void ExpectBuildSucceeded(const MaterialBuildResult& result)
{
    for (const auto& e : result.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(result.success);
    ASSERT_NE(result.package, nullptr);
    EXPECT_FALSE(result.package->stageBytes.at("vs").empty());
    EXPECT_FALSE(result.package->stageBytes.at("fs").empty());
}

// shaderc runs at optimization level zero here, so OpName debug info survives and a
// GLSL identifier that reached the compiled fragment stage is searchable in its SPIR-V.
bool FragmentSpvNames(const MaterialBuildResult& result, const std::string& needle)
{
    // ExpectBuildSucceeded's ASSERTs return from ExpectBuildSucceeded, not from the
    // TEST, so a failed build still reaches here — with no package to read.
    if (result.package == nullptr)
        return false;
    const auto it = result.package->stageBytes.find("fs");
    if (it == result.package->stageBytes.end())
        return false;
    const auto& spv = it->second;
    return std::search(spv.begin(), spv.end(), needle.begin(), needle.end()) != spv.end();
}

// What a compiled fragment stage declares about its depth output: the DepthLess and DepthReplacing
// execution modes and a FragDepth built-in.
struct FragmentDepthDeclarations
{
    bool DepthLess = false;
    bool DepthReplacing = false;
    bool FragDepth = false;
    bool Discards = false; // OpKill, OpTerminateInvocation or OpDemoteToHelperInvocation
};

FragmentDepthDeclarations FragmentDepth(const MaterialBuildResult& result)
{
    constexpr uint32_t kOpDecorate = 71;
    constexpr uint32_t kExecutionModeDepthReplacing = 12;
    constexpr uint32_t kExecutionModeDepthLess = 15;
    constexpr uint32_t kDecorationBuiltIn = 11;
    constexpr uint32_t kBuiltInFragDepth = 22;
    constexpr uint32_t kOpKill = 252;
    constexpr uint32_t kOpTerminateInvocation = 4416;
    constexpr uint32_t kOpDemoteToHelperInvocation = 5380;
    FragmentDepthDeclarations out{};
    if (result.package == nullptr)
        return out;
    const auto it = result.package->stageBytes.find("fs");
    if (it == result.package->stageBytes.end())
        return out;
    const auto words = GameEngine::Rendering::ReadSpirvWords(it->second);
    if (!words)
        return out;
    out.DepthLess = GameEngine::Rendering::SpirvExecutionModeOperands(*words, kExecutionModeDepthLess).has_value();
    out.DepthReplacing =
        GameEngine::Rendering::SpirvExecutionModeOperands(*words, kExecutionModeDepthReplacing).has_value();
    GameEngine::Rendering::ForEachSpirvInstruction(*words, [&out](uint32_t opcode, std::span<const uint32_t> operands) {
        // OpDecorate: the target id, the decoration, then the decoration's literal operands.
        if (opcode == kOpDecorate && operands.size() >= 3 && operands[1] == kDecorationBuiltIn)
            out.FragDepth |= operands[2] == kBuiltInFragDepth;
        out.Discards |= opcode == kOpKill || opcode == kOpTerminateInvocation || opcode == kOpDemoteToHelperInvocation;
        return true;
    });
    return out;
}

} // namespace

TEST(ForwardAdapterVariantCompile, ShippedDebugOverlayWorldPassSetCompiles)
{
    // ForwardPlus_DebugOverlay puts every StandardPBR material in the scene on
    // this variant. It is the shipped path, so it must build.
    const auto result = BuildStockMaterial("StandardPBR", kDebugOverlayWorldPass);
    SKIP_WITHOUT_SHADERC(result);
    ExpectBuildSucceeded(result);
}

TEST(ForwardAdapterVariantCompile, DebugOverlayGraphStillDeclaresTheMirroredKeywords)
{
    // Positive control for the constant above: if the shipped graph gains or
    // loses a keyword, the test above stops testing the shipped variant and this
    // one says so instead of quietly passing.
    const fs::path graph =
        TestPaths::StagedEngineAssetsDir() / "RenderPipelines" / "ForwardPlus_DebugOverlay.rendergraph";
    std::ifstream in(graph, std::ios::binary);
    ASSERT_TRUE(in.is_open()) << "shipped graph not found at " << PathToUtf8(graph);

    nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
    ASSERT_FALSE(j.is_discarded()) << "shipped graph is not valid JSON: " << PathToUtf8(graph);
    ASSERT_TRUE(j.contains("passes"));

    bool sawWorldPass = false;
    for (const auto& pass : j["passes"])
    {
        if (!pass.contains("type") || pass["type"] != "WorldRender")
            continue;
        sawWorldPass = true;
        const std::vector<std::string> keywords =
            pass.contains("keywords") ? pass["keywords"].get<std::vector<std::string>>()
                                      : std::vector<std::string>{};
        EXPECT_EQ(keywords, (std::vector<std::string>{"ForwardPlus"}))
            << "kDebugOverlayWorldPass no longer mirrors the shipped world pass";
    }
    EXPECT_TRUE(sawWorldPass) << "no WorldRender pass in " << PathToUtf8(graph);
}

TEST(ForwardAdapterVariantCompile, EveryPassKeywordCombinationCompilesForEveryLightingModel)
{
    // ParseWorldPassKeywords recognises exactly ForwardPlus, Instanced, Shadows
    // and IBL, so a pass node can author any subset of those; Instanced is always
    // present by the time the draw resolves. WorldRenderNode then ORs GTAO on top
    // per VIEW (whenever an AO PostProcessVolume is active), so it is an axis no
    // graph authors but every pass can reach. Crossed with the material's lighting
    // model, this is the whole space authored content can reach.
    for (const char* lightingModel : {"StandardPBR", "ShadowOnly", "Unlit"})
    {
        for (bool forwardPlus : {false, true})
        {
            for (bool shadows : {false, true})
            {
                for (bool ibl : {false, true})
                {
                    for (bool gtao : {false, true})
                    {
                        MaterialKeyword keywords = kWorldDrawBase;
                        if (forwardPlus)
                            keywords |= MaterialKeyword::ForwardPlus;
                        if (shadows)
                            keywords |= MaterialKeyword::Shadows;
                        if (ibl)
                            keywords |= MaterialKeyword::IBL;
                        if (gtao)
                            keywords |= MaterialKeyword::GTAO;

                        SCOPED_TRACE(std::string(lightingModel) +
                                     (forwardPlus ? " +ForwardPlus" : "") +
                                     (shadows ? " +Shadows" : "") + (ibl ? " +IBL" : "") +
                                     (gtao ? " +GTAO" : ""));
                        const auto result = BuildStockMaterial(lightingModel, keywords);
                        SKIP_WITHOUT_SHADERC(result);
                        ExpectBuildSucceeded(result);
                    }
                }
            }
        }
    }
}

// Material occlusion is an AMBIENT term, and the ambient term lives in ibl.glsl, so the
// variant that matters is IBL-on / GTAO-off: what the default editor and every scene
// without an AO PostProcessVolume actually renders. A keyword branch there silently
// dropped occlusion maps from indirect diffuse. Probing the compiled fragment SPIR-V
// rather than the shader source makes this a property of the shipped artifact: the
// occlusion response must be reachable from main() in BOTH variants.
TEST(ForwardAdapterVariantCompile, SurfaceOcclusionReachesIndirectDiffuseWithAndWithoutGtao)
{
    constexpr MaterialKeyword kIblWorldPass =
        kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows |
        MaterialKeyword::IBL;

    for (const bool gtao : {false, true})
    {
        SCOPED_TRACE(gtao ? "GTAO on" : "GTAO off (the default editor)");
        const auto keywords = gtao ? (kIblWorldPass | MaterialKeyword::GTAO) : kIblWorldPass;
        const auto result = BuildStockMaterial("StandardPBR", keywords);
        SKIP_WITHOUT_SHADERC(result);
        ExpectBuildSucceeded(result);
        EXPECT_TRUE(FragmentSpvNames(result, "GE_GtaoMultiBounce"))
            << "the occlusion response must reach indirect diffuse in this variant; "
               "gating it on the GTAO keyword discards every material occlusion map "
               "in scenes without an AO volume";
    }
}

// SSR uses actual forward material outputs, so test the relevant material
// cross-product through compose + shaderc instead of only compiling SSR itself.
TEST(ForwardAdapterVariantCompile, SssrExportsActualBaseLobeAcrossLayeredMaterials)
{
    const auto ssr = kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::IBL |
                     MaterialKeyword::SSSRNormalRoughness;
    for (auto extra : {MaterialKeyword::None, MaterialKeyword::GTAO,
        MaterialKeyword::ClearCoat | MaterialKeyword::CoatNormal | MaterialKeyword::Fuzz,
        MaterialKeyword::Anisotropy | MaterialKeyword::Iridescence | MaterialKeyword::DDGI})
    {
        SCOPED_TRACE(static_cast<uint64_t>(extra));
        const auto result = BuildStockMaterial("StandardPBR", ssr | extra);
        SKIP_WITHOUT_SHADERC(result);
        ExpectBuildSucceeded(result);
        EXPECT_TRUE(FragmentSpvNames(result, "oSpecularWeight"));
        EXPECT_TRUE(FragmentSpvNames(result, "oSpecularRadiance"));
    }
}

// The glass tint variant the light-space cascade draws writes the transmittance
// attachment, so it declares the colour output; the depth-only coverage shape
// declares none. A key carrying both is refused by name instead of failing on the
// undeclared output inside the tint block.
TEST(ForwardAdapterVariantCompile, GlassTintVariantCompilesAndRefusesTheDepthOnlyShapeByName)
{
    constexpr MaterialKeyword kGlassTint = kWorldDrawBase | MaterialKeyword::Transmission |
                                           MaterialKeyword::TransmissionThick |
                                           MaterialKeyword::DepthOnlyTransmissionColor;
    const auto tint = BuildStockMaterial("StandardPBR", kGlassTint, "Surfaces/standard_pbr.glsl");
    SKIP_WITHOUT_SHADERC(tint);
    ExpectBuildSucceeded(tint);
    EXPECT_TRUE(FragmentSpvNames(tint, "oColor")) << "the tint variant lost its transmittance output";

    const auto both = BuildStockMaterial(
        "StandardPBR", kGlassTint | MaterialKeyword::DepthOnlyFragment | MaterialKeyword::LodCrossfade,
        "Surfaces/standard_pbr.glsl");
    EXPECT_FALSE(both.success) << "a depth-only glass tint variant composed";
    bool named = false;
    for (const auto& e : both.errors)
        named = named || e.find("GE_DEPTH_ONLY_FRAGMENT and GE_GLASS_SHADOW_COLOR are different attachment shapes") !=
                             std::string::npos;
    EXPECT_TRUE(named) << "the refusal does not name the two keywords";
}

TEST(ForwardAdapterVariantCompile, SssrUnlitVariantKeepsSpecularOutputsInert)
{
    const auto result = BuildStockMaterial("Unlit", kWorldDrawBase | MaterialKeyword::SSSRNormalRoughness);
    SKIP_WITHOUT_SHADERC(result);
    ExpectBuildSucceeded(result);
}

TEST(ForwardAdapterVariantCompile, ShippedTexturedSurfacesUseAdapterTextureAliases)
{
    for (const auto* surface : {"standard_pbr", "textured_pbr", "unlit_textured"})
    {
        SCOPED_TRACE(surface);
        const std::string model = std::string(surface) == "unlit_textured" ? "Unlit" : "StandardPBR";
        for (const auto extra : {MaterialKeyword::None, MaterialKeyword::SSSRNormalRoughness})
        {
            const auto result = BuildStockMaterial(model,
                kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::IBL | extra,
                std::string("Surfaces/") + surface + ".glsl");
            SKIP_WITHOUT_SHADERC(result);
            ExpectBuildSucceeded(result);
        }
    }
}

// The relief's depth is the only thing that gives a fragment stage a depth output: a height-mapped
// material's prepass head and its colour pipeline without a prepass (ParallaxDepthOffset), and its
// colour pipeline after a prepass (ParallaxDepthFromPrepass), which tests at the depth it reads and does
// not march, declare a depth_less FragDepth; without those keywords none does.
TEST(ForwardAdapterVariantCompile, TheReliefDepthDeclaresDepthLessOnlyUnderItsKeyword)
{
    constexpr MaterialKeyword kColour = kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows;
    constexpr MaterialKeyword kPrepass = kWorldDrawBase | MaterialKeyword::DepthOnlyFragment;
    constexpr MaterialKeyword kOffset = MaterialKeyword::ParallaxDepthOffset;
    constexpr MaterialKeyword kFromPrepass = MaterialKeyword::ParallaxDepthFromPrepass;
    constexpr MaterialKeyword kMultisample = MaterialKeyword::ParallaxPrepassDepthMultisample;
    constexpr MaterialKeyword kTolerance = MaterialKeyword::ParallaxDepthTolerance;
    for (const MaterialKeyword keywords : {kColour | kOffset, kColour | kOffset | kTolerance, kPrepass | kOffset,
                                           kColour | kFromPrepass, kColour | kFromPrepass | kMultisample})
    {
        SCOPED_TRACE(static_cast<uint64_t>(keywords));
        const auto result = BuildStockMaterial("StandardPBR", keywords, "Surfaces/standard_pbr.glsl", true);
        SKIP_WITHOUT_SHADERC(result);
        ExpectBuildSucceeded(result);
        const FragmentDepthDeclarations depth = FragmentDepth(result);
        EXPECT_TRUE(depth.DepthLess);
        EXPECT_TRUE(depth.DepthReplacing);
        EXPECT_TRUE(depth.FragDepth);
        const bool fromPrepass = HasKeyword(keywords, kFromPrepass);
        EXPECT_EQ(FragmentSpvNames(result, "ge_prepassDepth"), fromPrepass);
        EXPECT_EQ(FragmentSpvNames(result, "gl_SampleMaskIn"), HasKeyword(keywords, kMultisample));
        // The read variant discards where the depth it read is a nearer surface inside the relief; the
        // opaque writers have nothing to discard. Only the kill instruction's presence is checked: a
        // discard whose condition is made always false keeps it, so only a deleted discard reads red.
        EXPECT_EQ(depth.Discards, fromPrepass);
        if (fromPrepass)
        {
            EXPECT_FALSE(FragmentSpvNames(result, "GE_ParallaxMarch(")) << "the colour pass reads the hit, never marches";
        }
    }
    for (const MaterialKeyword keywords : {kColour, kPrepass})
    {
        SCOPED_TRACE(static_cast<uint64_t>(keywords));
        const auto result = BuildStockMaterial("StandardPBR", keywords, "Surfaces/standard_pbr.glsl", true);
        SKIP_WITHOUT_SHADERC(result);
        ExpectBuildSucceeded(result);
        const FragmentDepthDeclarations depth = FragmentDepth(result);
        EXPECT_FALSE(depth.DepthLess);
        EXPECT_FALSE(depth.DepthReplacing);
        EXPECT_FALSE(depth.FragDepth);
        EXPECT_FALSE(FragmentSpvNames(result, "ge_prepassDepth"));
    }
}

#if defined(RENDERING_HAS_METAL)
// The color pass that reads the prepass depth also reads the input sample mask when the prepass is
// multisampled. SPIR-V alone does not show that Metal accepts the read, so each fragment is translated and
// compiled as MetalDevice does it.
TEST(ForwardAdapterVariantCompile, TheReliefDepthReadCompilesOnMetal)
{
    struct MetalScope
    {
        NS::AutoreleasePool* Pool = NS::AutoreleasePool::alloc()->init();
        MTL::Device* Device = MTL::CreateSystemDefaultDevice();
        ~MetalScope()
        {
            if (Device)
                Device->release();
            Pool->release();
        }
    } metal;
    if (metal.Device == nullptr)
        GTEST_SKIP() << "No Metal device available";
    constexpr MaterialKeyword kRead = MaterialKeyword::ParallaxDepthFromPrepass;
    constexpr MaterialKeyword kMultisampledRead = kRead | MaterialKeyword::ParallaxPrepassDepthMultisample;
    for (const MaterialKeyword keywords : {kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | kMultisampledRead,
                                           MaterialKeyword::ForwardPlus | kMultisampledRead,
                                           kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | kRead})
    {
        SCOPED_TRACE(static_cast<uint64_t>(keywords));
        const auto result = BuildStockMaterial("StandardPBR", keywords, "Surfaces/standard_pbr.glsl", true);
        SKIP_WITHOUT_SHADERC(result);
        ExpectBuildSucceeded(result);
        ASSERT_NE(result.package, nullptr);
        const std::vector<uint8_t>& fsSpv = result.package->stageBytes.at("fs");
        StageReflectionResult reflected{};
        std::string reflectError;
        ASSERT_TRUE(ReflectSpirv(ShaderStageKind::Fragment, reinterpret_cast<const uint32_t*>(fsSpv.data()),
                                 fsSpv.size() / 4u, ReflectionOptions{}, reflected, &reflectError))
            << reflectError;
        const std::vector<DescriptorSetLayoutDesc> layouts = MaterialBuilder::BuildSetLayouts(MergeStages({reflected}));
        std::vector<const DescriptorSetLayoutDesc*> layoutPointers;
        for (const DescriptorSetLayoutDesc& layout : layouts)
            layoutPointers.push_back(&layout);
        const MetalShaderTranslation translation =
            TranslateSpirvToMsl(fsSpv, MetalShaderStage::Fragment, layoutPointers, nullptr);
        ASSERT_TRUE(translation.Success) << "translation error: " << translation.Error;
        MTL::CompileOptions* options = MakeMetalCompileOptions();
        NS::Error* error = nullptr;
        MTL::Library* library = metal.Device->newLibrary(
            NS::String::string(translation.Msl.c_str(), NS::UTF8StringEncoding), options, &error);
        options->release();
        EXPECT_NE(library, nullptr) << "Metal refused the fragment: "
                                    << (error ? error->localizedDescription()->utf8String() : "no error");
        if (library)
            library->release();
    }
}
#endif

// A material that does not march compiles the same program whether or not the pass asked for the
// relief's depth, so turning it on for the world pass and the prepass recompiles nothing else.
TEST(ForwardAdapterVariantCompile, TheReliefDepthKeywordsLeaveAFlatMaterialsProgramUnchanged)
{
    constexpr MaterialKeyword kColour = kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows;
    constexpr MaterialKeyword kPrepass = kWorldDrawBase | MaterialKeyword::DepthOnlyFragment;
    constexpr MaterialKeyword kRelief = MaterialKeyword::ParallaxDepthOffset | MaterialKeyword::ParallaxDepthFromPrepass |
                                        MaterialKeyword::ParallaxPrepassDepthMultisample |
                                        MaterialKeyword::ParallaxDepthTolerance;
    for (const MaterialKeyword keywords : {kColour, kPrepass})
    {
        SCOPED_TRACE(static_cast<uint64_t>(keywords));
        const auto without = BuildStockMaterial("StandardPBR", keywords, "Surfaces/standard_pbr.glsl");
        const auto with = BuildStockMaterial("StandardPBR", keywords | kRelief, "Surfaces/standard_pbr.glsl");
        SKIP_WITHOUT_SHADERC(without);
        ExpectBuildSucceeded(without);
        ExpectBuildSucceeded(with);
        ASSERT_TRUE(without.package && with.package);
        EXPECT_EQ(without.package->stageBytes.at("fs"), with.package->stageBytes.at("fs"));
        EXPECT_EQ(without.package->stageBytes.at("vs"), with.package->stageBytes.at("vs"));
    }
}

namespace
{
// Whether a compiled program's fragment stage reads the view's metered exposure (set 0, binding 47).
bool FragmentReadsTheViewsExposure(const MaterialBuildResult& result)
{
    constexpr uint32_t kFragmentStageBit = 1u << 1;
    if (result.package == nullptr)
        return false;
    for (const DescriptorSetMeta& set : result.package->meta.Sets)
        for (const DescriptorBindingMeta& binding : set.Bindings)
            if (set.Set == 0u && binding.Name == "ExposureHistory" && binding.Binding == 47u &&
                (binding.StagesMask & kFragmentStageBit) != 0u)
                return true;
    return false;
}
} // namespace

// Every shading variant writes scene colour, which is stored at the frame's pre-exposure
// (GE_PreExposure), so it reads the view's exposure state whether or not its surface opts into the
// emissive exposure weight; the depth-only variant shades nothing and reads none. The motion-vector
// shape is pinned with the motion variant's tests (DeformationMotionVariantTests.cpp), which compose
// it on a surface with a vertex modifier.
TEST(ForwardAdapterVariantCompile, EveryShadingVariantReadsTheViewsExposure)
{
    constexpr MaterialKeyword kColour = kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows;
    constexpr MaterialKeyword kDepth = kWorldDrawBase | MaterialKeyword::DepthOnlyFragment;
    for (const char* surface : {"Surfaces/standard_pbr.glsl", "Surfaces/standard_pbr_extended.glsl"})
    {
        SCOPED_TRACE(surface);
        const auto colour = BuildStockMaterial("StandardPBR", kColour, surface);
        SKIP_WITHOUT_SHADERC(colour);
        ExpectBuildSucceeded(colour);
        EXPECT_TRUE(FragmentReadsTheViewsExposure(colour));
        const auto depth = BuildStockMaterial("StandardPBR", kDepth, surface);
        ExpectBuildSucceeded(depth);
        EXPECT_FALSE(FragmentReadsTheViewsExposure(depth));
    }
    const auto plain = BuildStockMaterial("StandardPBR", kColour);
    ExpectBuildSucceeded(plain);
    EXPECT_TRUE(FragmentReadsTheViewsExposure(plain))
        << "a surface without the emissive opt-in still stores its colour at the pre-exposure";
    const auto plainDepth = BuildStockMaterial("StandardPBR", kDepth);
    ExpectBuildSucceeded(plainDepth);
    EXPECT_FALSE(FragmentReadsTheViewsExposure(plainDepth));
}

// The far representation's bake draws the surface capture shape: three outputs that hold the surface's
// own channels, and no lighting, whatever lighting keywords the material and the pass carry. The bake's
// direct draws take the push-constant transform, so the variant has no Instanced keyword.
TEST(ForwardAdapterVariantCompile, SurfaceCaptureWritesTheSurfaceChannelsAndLightsNothing)
{
    constexpr MaterialKeyword kLit = MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | MaterialKeyword::IBL |
                                     MaterialKeyword::GTAO | MaterialKeyword::SSSRNormalRoughness |
                                     MaterialKeyword::HeightFog;
    constexpr MaterialKeyword kCapture = kLit | MaterialKeyword::AlphaTest | MaterialKeyword::SurfaceCapture;
    for (const char* surface : {"Surfaces/standard_pbr.glsl", "Surfaces/standard_pbr_extended.glsl"})
    {
        SCOPED_TRACE(surface);
        const auto capture = BuildStockMaterial("StandardPBR", kCapture, surface);
        SKIP_WITHOUT_SHADERC(capture);
        ExpectBuildSucceeded(capture);
        EXPECT_TRUE(FragmentSpvNames(capture, "oCaptureColor"));
        EXPECT_TRUE(FragmentSpvNames(capture, "oCaptureNormalDepth"));
        EXPECT_TRUE(FragmentSpvNames(capture, "oCaptureSurface"));
        EXPECT_FALSE(FragmentSpvNames(capture, "oColor")) << "the capture declared the shading output";
        EXPECT_FALSE(FragmentSpvNames(capture, "oNormalRoughness")) << "the capture declared the SSSR G-buffer";
        EXPECT_FALSE(FragmentReadsTheViewsExposure(capture)) << "the capture reads the view's exposure";
        EXPECT_TRUE(FragmentDepth(capture).Discards) << "the capture lost the material's alpha test";
    }

    const auto both = BuildStockMaterial("StandardPBR", kCapture | MaterialKeyword::DepthOnlyFragment);
    EXPECT_FALSE(both.success) << "a depth-only capture variant composed";
    bool named = false;
    for (const auto& e : both.errors)
        named = named || e.find("GE_SURFACE_CAPTURE and GE_DEPTH_ONLY_FRAGMENT are different attachment shapes") !=
                             std::string::npos;
    EXPECT_TRUE(named) << "the refusal does not name the two keywords";
}

namespace
{
// A surface beside a capture probe material whose base colour is the literal `baseColor`.
void WriteCaptureProbeSurface(const std::filesystem::path& surface, const char* baseColor)
{
    std::ofstream out(surface, std::ios::binary | std::ios::trunc);
    out << "SurfaceOutput EvaluateSurface(SurfaceInput sIn)\n{\n    SurfaceOutput so = DefaultSurfaceOutput();\n";
    out << "    so.baseColor = vec3(" << baseColor << ");\n    return so;\n}\n";
}

// The capture program's content key of `doc`, with the process-wide device defines left out.
std::string CaptureProgramKey(const MaterialDocument& doc, const std::filesystem::path& materialPath,
                              const MaterialBuildContext& context)
{
    std::string key;
    std::vector<std::string> errors;
    EXPECT_TRUE(ComputeMaterialProgramKey(doc, materialPath, context, MaterialKeyword::SurfaceCapture,
                                          VertexAttributeFlags::None, kDeviceDefines, key, errors))
        << (errors.empty() ? std::string{} : errors.front());
    return key;
}
} // namespace

// The far form's key holds the content key of its capture program: an edit of the surface the program
// composes is a new key, and the process-wide profile defines, which the bake leaves out, are not.
TEST(ForwardAdapterVariantCompile, TheCaptureProgramKeyFollowsItsSourcesAndNotTheProfileDefines)
{
    const std::filesystem::path root = MakeTempCacheRoot();
    const std::filesystem::path materialDir = root / "Materials";
    std::filesystem::create_directories(materialDir);
    const std::filesystem::path surface = materialDir / "capture_probe.glsl";
    const std::filesystem::path materialPath = materialDir / "capture_probe.material";
    WriteCaptureProbeSurface(surface, "0.25");

    MaterialDocument doc{};
    doc.materialName = "CaptureProbe";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "capture_probe.glsl";
    doc.alphaMode = MaterialAlphaMode::Mask;
    MaterialBuildContext context{};
    context.AdapterShaderDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    context.CacheRoot = root / "Cache";

    const std::string base = CaptureProgramKey(doc, materialPath, context);
    ASSERT_FALSE(base.empty());
    SetCompatShaderProfile(true);
    const std::string compat = CaptureProgramKey(doc, materialPath, context);
    SetCompatShaderProfile(false);
    EXPECT_EQ(compat, base) << "a profile define reached the capture program's key";

    WriteCaptureProbeSurface(surface, "0.375");
    // The edit is announced, as the editor's file watcher announces it (NotifyShaderSourcesChanged).
    ShaderSourceCache::Get().InvalidateAll();
    EXPECT_NE(CaptureProgramKey(doc, materialPath, context), base)
        << "an edit of the composed surface left the key as it was";

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

namespace
{
// The Forward+ lit world package of the surface that `graph` compiles to. The library holds the pseudo nodes only,
// so the graph wires engine inputs and properties into its sinks.
MaterialBuildResult BuildLitGraphMaterial(GameEngine::ShaderGraph::SgGraphDocument graph)
{
    using namespace GameEngine::ShaderGraph;
    SgNodeLibraryIndex library;
    RegisterPseudoNodes(library);
    const SgCompileResult compiled = SgGraphCompiler::Compile(graph, library);
    if (!compiled.Success)
    {
        ADD_FAILURE() << (compiled.Errors.empty() ? "" : compiled.Errors.front().Message);
        return {};
    }
    graph.VariantDefines = compiled.VariantDefines;

    const fs::path root = MakeTempCacheRoot();
    const fs::path materialDir = root / "Materials";
    fs::create_directories(materialDir);
    {
        std::ofstream out(materialDir / "graph_probe.glsl", std::ios::binary | std::ios::trunc);
        out << SerializeGraphFileText(graph, compiled.Body);
    }
    MaterialDocument doc{};
    doc.materialName = graph.GraphName;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "graph_probe.glsl";
    MaterialBuildContext context{};
    context.AdapterShaderDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    context.CacheRoot = root / "Cache";
    constexpr MaterialKeyword kLitWorld = kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows |
                                          MaterialKeyword::IBL;
    auto result = BuildMaterialToShaderPackage(doc, materialDir / "graph_probe.material", graph.GraphName, context,
                                               ShaderSourceKind::SpirV, kLitWorld);
    std::error_code ec;
    fs::remove_all(root, ec);
    return result;
}
} // namespace

// A shader graph that reads CameraPosition and ViewVector compiles in the Forward+ lit arm, which declares no
// camera block: the fragment stage reads both pins through the surface input. The vertex stage reads ViewVector.
TEST(ForwardAdapterVariantCompile, AGraphReadingTheCameraPinsCompilesInTheForwardPlusLitArm)
{
    using namespace GameEngine::ShaderGraph;
    SgGraphDocument graph;
    graph.GraphName = "CameraPinsProbe";
    graph.Nodes.push_back({"in", "EngineInput", 0.f, 0.f, {}});
    graph.Nodes.push_back({"out", "SurfaceOutput", 200.f, 0.f, {}});
    graph.Nodes.push_back({"vout", "VertexOutput", 200.f, 200.f, {}});
    graph.Edges.push_back({"in", "CameraPosition", "out", "BaseColor"});
    graph.Edges.push_back({"in", "ViewVector", "out", "Emissive"});
    graph.Edges.push_back({"in", "ViewVector", "vout", "PositionOffset"});
    const MaterialBuildResult result = BuildLitGraphMaterial(graph);
    SKIP_WITHOUT_SHADERC(result);
    ExpectBuildSucceeded(result);
}

// An edge from a property compiles to SPIR-V: a color, a float on its own port and a float that a vector port
// widens.
TEST(ForwardAdapterVariantCompile, AGraphWithEdgesFromPropertiesCompiles)
{
    using namespace GameEngine::ShaderGraph;
    SgGraphDocument graph;
    graph.GraphName = "PropertyEdgesProbe";
    graph.Properties.push_back({"uBaseColor", "vec3", "1, 0.5, 0.2", "", "", "color", false});
    graph.Properties.push_back({"uRoughness", "float", "0.4", "", "", "", false});
    graph.Properties.push_back({"uGlow", "float", "0.25", "", "", "", false});
    graph.Nodes.push_back({"out", "SurfaceOutput", 200.f, 0.f, {}});
    graph.Edges.push_back({"uBaseColor", "value", "out", "BaseColor"});
    graph.Edges.push_back({"uRoughness", "value", "out", "Roughness"});
    graph.Edges.push_back({"uGlow", "value", "out", "Emissive"});
    const MaterialBuildResult result = BuildLitGraphMaterial(graph);
    SKIP_WITHOUT_SHADERC(result);
    ExpectBuildSucceeded(result);
}

namespace
{
// A material document built as registration builds it (BuildMaterialToShaderPackage derives the alpha
// mode's and the blend's keywords from the document).
MaterialBuildResult BuildDocument(MaterialDocument doc, MaterialKeyword keywords)
{
    doc.materialName = "ForwardAdapterFogProbe";
    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    ctx.CacheRoot = MakeTempCacheRoot();
    auto result = BuildMaterialToShaderPackage(doc, TestPaths::StagedEngineAssetsDir() / "Materials" /
                                                        "ForwardAdapterFogProbe.material",
                                               "ForwardAdapterFogProbe", ctx, ShaderSourceKind::SpirV, keywords);
    std::error_code ec;
    fs::remove_all(ctx.CacheRoot, ec);
    return result;
}

// The set-0 bindings a compiled fragment stage declares, by name.
bool FragmentDeclares(const MaterialBuildResult& result, const std::string& name, uint32_t binding)
{
    constexpr uint32_t kFragmentStageBit = 1u << 1;
    if (result.package == nullptr)
        return false;
    for (const DescriptorSetMeta& set : result.package->meta.Sets)
        for (const DescriptorBindingMeta& b : set.Bindings)
            if (set.Set == 0u && b.Name == name && b.Binding == binding && (b.StagesMask & kFragmentStageBit) != 0u)
                return true;
    return false;
}

// One colour variant the fog reaches: its document and the pass keywords it is drawn with.
struct FoggedVariant
{
    const char* Name;
    MaterialDocument Document;
    MaterialKeyword PassKeywords;
};

std::vector<FoggedVariant> FoggedVariants()
{
    constexpr MaterialKeyword kWorld = kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows |
                                       MaterialKeyword::IBL;
    std::vector<FoggedVariant> variants;
    MaterialDocument opaque{};
    opaque.lightingModel = "StandardPBR";
    variants.push_back({"opaque", opaque, kWorld});
    variants.push_back({"opaque with reflections", opaque, kWorld | MaterialKeyword::SSSRNormalRoughness});
    MaterialDocument masked = opaque;
    masked.alphaMode = MaterialAlphaMode::Mask;
    variants.push_back({"alpha tested", masked, kWorld});
    MaterialDocument unlit{};
    unlit.lightingModel = "Unlit";
    variants.push_back({"unlit", unlit, kWorld});
    MaterialDocument blended = opaque;
    blended.alphaMode = MaterialAlphaMode::Blend;
    variants.push_back({"straight alpha", blended, kWorld});
    MaterialDocument additive = blended;
    additive.blend = MaterialBlendState{MaterialBlendFactor::One, MaterialBlendFactor::One};
    variants.push_back({"additive", additive, kWorld});
    MaterialDocument multiply = blended;
    multiply.blend = MaterialBlendState{MaterialBlendFactor::DstColor, MaterialBlendFactor::Zero};
    variants.push_back({"multiply", multiply, kWorld});
    variants.push_back({"glass over the scene grab", opaque,
                        kWorld | MaterialKeyword::Transmission | MaterialKeyword::SceneColorGrab});
    return variants;
}
} // namespace

// The zero-cost proof of the fog's pass keywords: a colour variant declares the height fog's parameters
// (set 0, binding 52) and the sky backdrop its colour can come from (binding 53) exactly when it is
// compiled with HeightFog, and the volumetric fog's block, volume and irradiance cube (54 to 56) exactly
// when it is compiled with VolumetricFog, which reaches blended and transmissive materials only, and
// the resolved clouds (57) exactly when it is compiled with VolumetricClouds.
TEST(ForwardAdapterVariantCompile, FoggedVariantDeclaresTheFogsAndTheSkyBackdrop)
{
    for (const FoggedVariant& variant : FoggedVariants())
    {
        SCOPED_TRACE(variant.Name);
        const auto plain = BuildDocument(variant.Document, variant.PassKeywords);
        SKIP_WITHOUT_SHADERC(plain);
        ExpectBuildSucceeded(plain);
        EXPECT_FALSE(FragmentDeclares(plain, "HeightFogParams", 52));
        EXPECT_FALSE(FragmentDeclares(plain, "ge_skyBackdrop", 53));
        EXPECT_FALSE(FragmentDeclares(plain, "VolumetricFogParams", 54));

        const auto fogged = BuildDocument(variant.Document, variant.PassKeywords | MaterialKeyword::HeightFog);
        ExpectBuildSucceeded(fogged);
        EXPECT_TRUE(FragmentDeclares(fogged, "HeightFogParams", 52));
        EXPECT_TRUE(FragmentDeclares(fogged, "ge_skyBackdrop", 53));
        EXPECT_FALSE(FragmentDeclares(fogged, "VolumetricFogParams", 54));

        const bool takesVolumetric = variant.Document.alphaMode == MaterialAlphaMode::Blend;
        const auto both = BuildDocument(variant.Document, variant.PassKeywords | MaterialKeyword::HeightFog |
                                                              (takesVolumetric ? MaterialKeyword::VolumetricFog |
                                                                                     MaterialKeyword::VolumetricClouds
                                                                               : MaterialKeyword::None));
        ExpectBuildSucceeded(both);
        EXPECT_EQ(FragmentDeclares(both, "VolumetricFogParams", 54), takesVolumetric);
        EXPECT_EQ(FragmentDeclares(both, "ge_volumetricFog", 55), takesVolumetric);
        EXPECT_EQ(FragmentDeclares(both, "ge_volumetricFogIrradiance", 56), takesVolumetric);
        EXPECT_EQ(FragmentDeclares(both, "ge_volumetricClouds", 57), takesVolumetric);
    }
}

// An IBL colour variant compiles the sky light by height only with a sky light keyword; without one it reads
// the cubes as they are and declares no sky light field. SkyLightFlatHeight compiles the flat planet's lift
// and no sphere path (cube turn, table read, table); SkyLightSphere compiles the sphere path and no flat
// planet's lift. Both read the column for the bake eye's term.
TEST(ForwardAdapterVariantCompile, OnlyTheSkyLightKeywordsCompileTheSkyLightByHeight)
{
    constexpr MaterialKeyword kWorld = kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows |
                                       MaterialKeyword::IBL;
    MaterialDocument opaque{};
    opaque.lightingModel = "StandardPBR";
    const auto off = BuildDocument(opaque, kWorld);
    SKIP_WITHOUT_SHADERC(off);
    ExpectBuildSucceeded(off);
    for (const char* name : {"GE_SkyLightLifted", "GE_SkyLightColumnAt", "GE_SkyLightToCube", "skyLightPlanet",
                             "skyLightColumn", "skyLightIrradiance"})
        EXPECT_FALSE(FragmentSpvNames(off, name)) << name;
    EXPECT_TRUE(FragmentSpvNames(off, "ambientFloorParams")) << "the variant lost the environment block";

    const auto flat = BuildDocument(opaque, kWorld | MaterialKeyword::SkyLightFlatHeight);
    ExpectBuildSucceeded(flat);
    EXPECT_FALSE(FragmentSpvNames(flat, "GE_SkyLightToCube"));
    EXPECT_FALSE(FragmentSpvNames(flat, "GE_SkyLightTableRow"));
    EXPECT_FALSE(FragmentSpvNames(flat, "skyLightIrradiance"));
    EXPECT_TRUE(FragmentSpvNames(flat, "GE_SkyLightLifted"));
    EXPECT_TRUE(FragmentSpvNames(flat, "skyLightColumn"));

    const auto sphere = BuildDocument(opaque, kWorld | MaterialKeyword::SkyLightSphere);
    ExpectBuildSucceeded(sphere);
    EXPECT_TRUE(FragmentSpvNames(sphere, "GE_SkyLightToCube"));
    EXPECT_TRUE(FragmentSpvNames(sphere, "GE_SkyLightTableRow"));
    EXPECT_TRUE(FragmentSpvNames(sphere, "skyLightIrradiance"));
    EXPECT_FALSE(FragmentSpvNames(sphere, "GE_SkyLightLifted"));
    EXPECT_TRUE(FragmentSpvNames(sphere, "GE_SkyLightColumnAt"));
    EXPECT_TRUE(FragmentSpvNames(sphere, "skyLightColumn"));
}

// The fog's keywords change no other program: a blend's keyword, which only the fog reads, leaves its
// program as the straight-alpha one without the fog, and the shapes that shade nothing (the depth-only
// coverage variant) compose the same program with the fog's pass keywords as without.
TEST(ForwardAdapterVariantCompile, TheFogKeywordsLeaveAnUnfoggedProgramUnchanged)
{
    constexpr MaterialKeyword kWorld = kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows |
                                       MaterialKeyword::IBL;
    MaterialDocument blended{};
    blended.lightingModel = "StandardPBR";
    blended.alphaMode = MaterialAlphaMode::Blend;
    MaterialDocument additive = blended;
    additive.blend = MaterialBlendState{MaterialBlendFactor::One, MaterialBlendFactor::One};
    const auto straight = BuildDocument(blended, kWorld);
    SKIP_WITHOUT_SHADERC(straight);
    const auto added = BuildDocument(additive, kWorld);
    ExpectBuildSucceeded(straight);
    ExpectBuildSucceeded(added);
    ASSERT_TRUE(straight.package && added.package);
    EXPECT_EQ(straight.package->stageBytes.at("fs"), added.package->stageBytes.at("fs"));
    EXPECT_EQ(straight.package->stageBytes.at("vs"), added.package->stageBytes.at("vs"));

    MaterialDocument masked{};
    masked.lightingModel = "StandardPBR";
    masked.alphaMode = MaterialAlphaMode::Mask;
    constexpr MaterialKeyword kCoverage = kWorldDrawBase | MaterialKeyword::DepthOnlyFragment;
    const auto coverage = BuildDocument(masked, kCoverage);
    const auto coverageFogged =
        BuildDocument(masked, kCoverage | MaterialKeyword::HeightFog | MaterialKeyword::VolumetricFog);
    ExpectBuildSucceeded(coverage);
    ExpectBuildSucceeded(coverageFogged);
    ASSERT_TRUE(coverage.package && coverageFogged.package);
    EXPECT_EQ(coverage.package->stageBytes.at("fs"), coverageFogged.package->stageBytes.at("fs"));
}

// A Mask head the prepass skips for a binding it cannot resolve must not test Equal in the color pass. Both
// passes resolve a binding by name from the same sources (the draw's push constants, the pass's table, the
// material), so the prepass program declares no binding that the color program, with no pass keyword, does not.
TEST(ForwardAdapterVariantCompile, AMaskPrepassProgramDeclaresOnlyBindingsItsColorProgramDeclares)
{
    MaterialDocument masked{};
    masked.lightingModel = "StandardPBR";
    masked.alphaMode = MaterialAlphaMode::Mask;
    for (const char* surface : {"", "Surfaces/standard_pbr.glsl"})
    {
        SCOPED_TRACE(surface);
        masked.surfaceShader = surface;
        const auto color = BuildDocument(masked, kWorldDrawBase);
        SKIP_WITHOUT_SHADERC(color);
        const auto prepass = BuildDocument(masked, kWorldDrawBase | MaterialKeyword::DepthOnlyFragment);
        ExpectBuildSucceeded(color);
        ExpectBuildSucceeded(prepass);
        ASSERT_TRUE(color.package && prepass.package);
        for (const DescriptorSetMeta& set : prepass.package->meta.Sets)
            for (const DescriptorBindingMeta& binding : set.Bindings)
            {
                const auto colorSet =
                    std::find_if(color.package->meta.Sets.begin(), color.package->meta.Sets.end(),
                                 [&set](const DescriptorSetMeta& candidate) { return candidate.Set == set.Set; });
                const bool declared =
                    colorSet != color.package->meta.Sets.end() &&
                    std::any_of(colorSet->Bindings.begin(), colorSet->Bindings.end(),
                                [&binding](const DescriptorBindingMeta& candidate)
                                {
                                    return candidate.Binding == binding.Binding && candidate.Name == binding.Name &&
                                           candidate.Type == binding.Type && candidate.Count == binding.Count;
                                });
                EXPECT_TRUE(declared) << "set " << set.Set << " binding " << binding.Binding << " ('"
                                      << binding.Name << "') is declared by the prepass program only";
            }
    }
}

namespace
{
// The first component of each variable, built-ins aside, that `io` declares at `location`.
std::vector<uint32_t> ComponentsAtLocation(const std::vector<StageIO>& io, uint32_t location)
{
    std::vector<uint32_t> components;
    for (const StageIO& variable : io)
        if (!variable.Builtin && variable.Location == location)
            components.push_back(variable.Component);
    return components;
}
} // namespace

// WGSL has no component qualifier: the web cook's translator takes two variables on one location as
// two bindings there and refuses the stage. So a crossfade tail, colour and depth-only, declares ONE
// variable at the flags location, at component 0, on both sides of the interface.
TEST(ForwardAdapterVariantCompile, ACrossfadeTailDeclaresOneVariableAtTheFlagsLocation)
{
    constexpr uint32_t kFlagsLocation = 14;
    constexpr MaterialKeyword kColour = kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows;
    constexpr MaterialKeyword kPrepass = kWorldDrawBase | MaterialKeyword::DepthOnlyFragment;
    for (const MaterialKeyword keywords :
         {kColour | MaterialKeyword::LodCrossfade, kPrepass | MaterialKeyword::LodCrossfade})
    {
        SCOPED_TRACE(static_cast<uint64_t>(keywords));
        const auto result = BuildStockMaterial("StandardPBR", keywords);
        SKIP_WITHOUT_SHADERC(result);
        ExpectBuildSucceeded(result);
        ASSERT_NE(result.package, nullptr);
        const auto& stages = result.package->meta.Stages;
        const auto vertex = stages.find("vs");
        const auto fragment = stages.find("fs");
        ASSERT_TRUE(vertex != stages.end() && fragment != stages.end());
        EXPECT_EQ(ComponentsAtLocation(vertex->second.Outputs, kFlagsLocation), std::vector<uint32_t>{0u});
        EXPECT_EQ(ComponentsAtLocation(fragment->second.Inputs, kFlagsLocation), std::vector<uint32_t>{0u});
    }
}

namespace
{
constexpr uint32_t kProbeWidth = 64;
constexpr uint32_t kProbeHeight = 8;

std::vector<uint8_t> DrawAdapterProbe(IDevice& device,
                                     const ShaderProgramCompileResult& program,
                                     bool alphaToCoverage)
{
    TextureDesc texture{};
    texture.width = kProbeWidth;
    texture.height = kProbeHeight;
    texture.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    texture.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::TransferSrc);
    texture.sampleCount = alphaToCoverage ? 4u : 1u;
    const TextureHandle target = device.CreateTexture(texture);
    texture.sampleCount = 1;
    const TextureHandle resolved = alphaToCoverage ? device.CreateTexture(texture) : target;
    const size_t bytes = size_t(kProbeWidth) * kProbeHeight * 4;
    const BufferHandle readback = device.CreateReadbackBuffer(bytes);
    PipelineDesc pipeline{};
    pipeline.type = PipelineType::Graphics;
    pipeline.vertexShader = program.stageBytes.at("vs");
    pipeline.pixelShader = program.stageBytes.at("fs");
    pipeline.colorAttachmentFormats = {texture.format};
    pipeline.rasterizationSamples = alphaToCoverage ? 4u : 1u;
    pipeline.rasterizationState.cullMode = CullModeFlagBits::None;
    pipeline.depthStencilState.depthTestEnable = false;
    pipeline.depthStencilState.depthWriteEnable = false;
    pipeline.colorBlendState.alphaToCoverageEnable = alphaToCoverage;
    pipeline.debugName = "ForwardAdapterAlphaProbe";
    const PipelineHandle handle = device.CreatePipeline(pipeline);
    EXPECT_TRUE(target.IsValid() && resolved.IsValid() && readback.IsValid() && handle.IsValid());
    std::vector<uint8_t> pixels;
    if (target.IsValid() && resolved.IsValid() && readback.IsValid() && handle.IsValid())
    {
        auto commands = device.CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->Barrier(ResourceBarrier::CreateTextureBarrier(target, ResourceState::Undefined,
                                                                 ResourceState::RenderTarget));
        if (alphaToCoverage)
            commands->Barrier(ResourceBarrier::CreateTextureBarrier(resolved, ResourceState::Undefined,
                                                                     ResourceState::RenderTarget));
        RenderPassDesc pass{};
        pass.colorTargetCount = 1;
        pass.colorTargets[0] = target;
        if (alphaToCoverage)
            pass.resolveColorTargets[0] = resolved;
        pass.clearColor[0] = true;
        pass.clearColorValue[0] = ColorLinear(0.0f, 0.0f, 0.0f, 0.0f);
        pass.colorStoreOp[0] = RenderPassDesc::StoreOp::Store;
        commands->BeginRenderPass(pass);
        commands->SetViewport(0, 0, float(kProbeWidth), float(kProbeHeight));
        commands->SetScissor(0, 0, kProbeWidth, kProbeHeight);
        commands->SetPipeline(handle);
        commands->Draw(3);
        commands->EndRenderPass();
        commands->Barrier(ResourceBarrier::CreateTextureBarrier(resolved, ResourceState::RenderTarget,
                                                                 ResourceState::CopySource));
        commands->CopyTextureToBuffer(resolved, readback, kProbeWidth, kProbeHeight);
        commands->End();
        device.ExecuteCommandLists({commands.get()});
        device.WaitForIdle();
        const auto* mapped = static_cast<const uint8_t*>(device.MapBuffer(readback));
        EXPECT_NE(mapped, nullptr);
        if (mapped)
        {
            pixels.assign(mapped, mapped + bytes);
            device.UnmapBuffer(readback);
        }
    }
    if (handle.IsValid()) device.DestroyPipeline(handle);
    if (readback.IsValid()) device.DestroyBuffer(readback);
    if (alphaToCoverage && resolved.IsValid()) device.DestroyTexture(resolved);
    if (target.IsValid()) device.DestroyTexture(target);
    return pixels;
}

// The text of `relativePath` under the staged shader folder, empty when it is missing.
std::string ReadStagedShader(const char* relativePath)
{
    const fs::path path = GameEngine::Rendering::Tests::GetAdapterShaderDir() / relativePath;
    std::ifstream input(path, std::ios::binary);
    EXPECT_TRUE(input.good()) << PathToUtf8(path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
} // namespace

// Execute the adapter's actual alpha block on the GPU. The four stripes supply opacity
// 0, 1/3, 2/3 and 1: ordinary opaque output must cover all of them, Blend must retain
// their alpha, and an explicitly declared coverage surface must keep partial MSAA samples.
// The block is read from the staged adapter, never copied into this oracle.
TEST(ForwardAdapterAlphaReadback, OpaqueBlendAndExplicitCoverageKeepTheirDistinctContracts)
{
    const fs::path adapter = GameEngine::Rendering::Tests::GetAdapterShaderDir() /
                             "Adapters/adapter_forward.glsl";
    std::ifstream input(adapter, std::ios::binary);
    ASSERT_TRUE(input.good()) << PathToUtf8(adapter);
    const std::string source{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    const size_t begin = source.find("    float alpha = outputAlpha;");
    ASSERT_NE(begin, std::string::npos);
    const size_t end = source.find("#ifdef GE_LOD_CROSSFADE", begin);
    ASSERT_NE(end, std::string::npos);
    const std::string alphaBlock = source.substr(begin, end - begin);

    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableSwapchain = false;
    desc.enableDynamicRendering = true;
    desc.enableDebugLayer = true;
    auto device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";
    if (!device->GetValidationStats().Enabled)
    {
        device->Shutdown();
        GTEST_SKIP() << "Vulkan validation layer unavailable";
    }
    const fs::path cache = MakeTempCacheRoot();
    for (int mode = 0; mode < 3; ++mode)
    {
        SCOPED_TRACE(mode == 0 ? "opaque" : mode == 1 ? "blend" : "coverage");
        ShaderProgramCompileRequest request{};
        request.debugName = "ForwardAdapterAlphaProbe";
        request.cacheRoot = cache;
        request.baseDirectory = adapter.parent_path();
        ShaderStageCompileSpec vertex{};
        vertex.stage = "vs";
        vertex.sourcePath = "alpha-probe.vert";
        vertex.inlineSource = R"(#version 450
void main()
{
    const vec2 positions[3] = vec2[3](vec2(-1, -1), vec2(3, -1), vec2(-1, 3));
    gl_Position = vec4(positions[gl_VertexIndex], 0.5, 1);
}
)";
        ShaderStageCompileSpec fragment{};
        fragment.stage = "fs";
        fragment.sourcePath = "alpha-probe.frag";
        if (mode == 1) fragment.defines = {"GE_ALPHA_BLEND"};
        if (mode == 2) fragment.defines = {"GE_SURFACE_ALPHA_TO_COVERAGE"};
        fragment.inlineSource = "#version 450\nlayout(location=0) out vec4 color;\nvoid main() {\n"
                                "float outputAlpha = float(uint(gl_FragCoord.x) / 16u) / 3.0;\n" +
                                alphaBlock + "\ncolor = vec4(1, 1, 1, alpha);\n}\n";
        request.stages = {vertex, fragment};
        ShaderProgramCompileResult program{};
        std::string error;
        const bool compiled = ShaderCompileService::CompileProgramToCache(
            request, ShaderSourceKind::SpirV, program, &error);
        EXPECT_TRUE(compiled) << error;
        if (!compiled) continue;
        const auto pixels = DrawAdapterProbe(*device, program, mode == 2);
        EXPECT_EQ(pixels.size(), size_t(kProbeWidth) * kProbeHeight * 4);
        if (pixels.empty()) continue;
        size_t partial = 0;
        for (uint32_t y = 0; y < kProbeHeight; ++y)
            for (uint32_t x = 0; x < kProbeWidth; ++x)
            {
                const size_t at = (size_t(y) * kProbeWidth + x) * 4;
                const uint32_t stripe = x / 16;
                if (mode == 2)
                {
                    if (stripe == 0) EXPECT_EQ(pixels[at], 0);
                    else if (stripe == 3) EXPECT_EQ(pixels[at], 255);
                    else partial += pixels[at] > 0 && pixels[at] < 255;
                }
                else
                {
                    EXPECT_EQ(pixels[at], 255);
                    EXPECT_NEAR(pixels[at + 3], mode == 0 ? 255 : stripe * 85, 1);
                }
            }
        if (mode == 2)
        {
            EXPECT_GT(partial, size_t(kProbeWidth) * kProbeHeight / 4)
                << "the coverage material lost its fractional sample masks";
        }
    }
    EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    device->Shutdown();
    std::error_code ec;
    fs::remove_all(cache, ec);
}

namespace
{
constexpr uint32_t kMaskProbeSize = 64;

// The masked-surface probe's programs: a background and a masked triangle, each with a depth-only
// and a colour program. The masked fragments run the adapter's own alpha block on a per-pixel alpha.
struct MaskProbePrograms
{
    ShaderProgramCompileResult BackgroundDepth;
    ShaderProgramCompileResult BackgroundColour;
    ShaderProgramCompileResult MaskDepth;
    ShaderProgramCompileResult MaskColour;
};

// How one probe frame draws the masked triangle: in the prepass or not, and in the colour pass with
// the nearer-or-equal test or the Equal test. Both run the cutoff.
struct MaskProbeArm
{
    bool PrepassDrawsMask = true;
    bool ColourTestsCoverage = false;
};

constexpr const char* kMaskProbeBackgroundVs = R"(#version 450
invariant gl_Position;
void main()
{
    const vec2 positions[3] = vec2[3](vec2(-1, -1), vec2(3, -1), vec2(-1, 3));
    gl_Position = vec4(positions[gl_VertexIndex], 0.2, 1);
}
)";

// Slanted edges, so a 4x target has partly covered pixels along them.
constexpr const char* kMaskProbeSurfaceVs = R"(#version 450
invariant gl_Position;
void main()
{
    const vec2 positions[3] = vec2[3](vec2(-0.9, -0.8), vec2(0.85, -0.55), vec2(-0.3, 0.9));
    gl_Position = vec4(positions[gl_VertexIndex], 0.5, 1);
}
)";

// A per-pixel alpha from 0 to 1 against a cutoff of 0.5, and the names the adapter's block reads.
constexpr const char* kMaskProbeAlpha =
    "struct ProbeProps { float alphaCutoff; };\n"
    "const ProbeProps Props = ProbeProps(0.5);\n"
    "float ProbeAlpha() { return float((uint(gl_FragCoord.x) * 7u + uint(gl_FragCoord.y) * 13u) % 17u) / 16.0; }\n";

bool CompileMaskProbeProgram(const fs::path& cache, const fs::path& adapterDir, const char* vertexSource,
                             const std::string& fragmentSource, std::vector<std::string> defines,
                             ShaderProgramCompileResult& out)
{
    ShaderProgramCompileRequest request{};
    request.debugName = "MaskCoverageProbe";
    request.cacheRoot = cache;
    request.baseDirectory = adapterDir;
    ShaderStageCompileSpec vertex{};
    vertex.stage = "vs";
    vertex.sourcePath = "mask-probe.vert";
    vertex.inlineSource = vertexSource;
    ShaderStageCompileSpec fragment{};
    fragment.stage = "fs";
    fragment.sourcePath = "mask-probe.frag";
    fragment.defines = std::move(defines);
    fragment.inlineSource = fragmentSource;
    request.stages = {vertex, fragment};
    std::string error;
    const bool compiled = ShaderCompileService::CompileProgramToCache(request, ShaderSourceKind::SpirV, out, &error);
    EXPECT_TRUE(compiled) << error;
    return compiled;
}

PipelineHandle CreateMaskProbePipeline(IDevice& device, const ShaderProgramCompileResult& program, uint32_t samples,
                                       bool colour, bool depthWrite, CompareOp depthCompare)
{
    PipelineDesc pipeline{};
    pipeline.type = PipelineType::Graphics;
    pipeline.vertexShader = program.stageBytes.at("vs");
    pipeline.pixelShader = program.stageBytes.at("fs");
    if (colour)
        pipeline.colorAttachmentFormats = {static_cast<uint32_t>(TextureFormat::RGBA8_UNORM)};
    pipeline.depthAttachmentFormat = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    pipeline.rasterizationSamples = samples;
    pipeline.rasterizationState.cullMode = CullModeFlagBits::None;
    pipeline.depthStencilState.depthTestEnable = true;
    pipeline.depthStencilState.depthWriteEnable = depthWrite;
    pipeline.depthStencilState.depthCompareOp = depthCompare;
    pipeline.debugName = "MaskCoverageProbe";
    return device.CreatePipeline(pipeline);
}

// One frame of the probe: a depth prepass (the background, and the masked triangle with its cutoff
// unless the arm skips it), then a colour pass that attaches that depth read-only and draws the
// background and the masked triangle as the arm says. Returns the resolved RGBA8 pixels.
std::vector<uint8_t> DrawMaskProbe(IDevice& device, const MaskProbePrograms& programs, uint32_t samples,
                                   MaskProbeArm arm)
{
    TextureDesc depthDesc{};
    depthDesc.width = kMaskProbeSize;
    depthDesc.height = kMaskProbeSize;
    depthDesc.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    depthDesc.usage = static_cast<uint32_t>(TextureUsage::DepthStencil);
    depthDesc.sampleCount = samples;
    TextureDesc colourDesc = depthDesc;
    colourDesc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    colourDesc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::TransferSrc);
    const TextureHandle depth = device.CreateTexture(depthDesc);
    const TextureHandle colour = device.CreateTexture(colourDesc);
    colourDesc.sampleCount = 1;
    const TextureHandle resolved = samples > 1 ? device.CreateTexture(colourDesc) : colour;
    const size_t bytes = size_t(kMaskProbeSize) * kMaskProbeSize * 4;
    const BufferHandle readback = device.CreateReadbackBuffer(bytes);
    const CompareOp maskCompare = arm.ColourTestsCoverage ? CompareOp::Equal : CompareOp::GreaterOrEqual;
    const PipelineHandle pipelines[4] = {
        CreateMaskProbePipeline(device, programs.BackgroundDepth, samples, false, true, CompareOp::GreaterOrEqual),
        CreateMaskProbePipeline(device, programs.MaskDepth, samples, false, true, CompareOp::GreaterOrEqual),
        CreateMaskProbePipeline(device, programs.BackgroundColour, samples, true, false, CompareOp::GreaterOrEqual),
        CreateMaskProbePipeline(device, programs.MaskColour, samples, true, false, maskCompare)};
    const bool ready = depth.IsValid() && colour.IsValid() && resolved.IsValid() && readback.IsValid() &&
                       std::all_of(std::begin(pipelines), std::end(pipelines),
                                   [](PipelineHandle pipeline) { return pipeline.IsValid(); });
    EXPECT_TRUE(ready);
    std::vector<uint8_t> pixels;
    if (ready)
    {
        auto commands = device.CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->Barrier(
            ResourceBarrier::CreateTextureBarrier(depth, ResourceState::Undefined, ResourceState::DepthWrite));
        RenderPassDesc prepass{};
        prepass.depthTarget = depth;
        prepass.clearColor[0] = false;
        commands->BeginRenderPass(prepass);
        commands->SetViewport(0, 0, float(kMaskProbeSize), float(kMaskProbeSize));
        commands->SetScissor(0, 0, kMaskProbeSize, kMaskProbeSize);
        commands->SetPipeline(pipelines[0]);
        commands->Draw(3);
        if (arm.PrepassDrawsMask)
        {
            commands->SetPipeline(pipelines[1]);
            commands->Draw(3);
        }
        commands->EndRenderPass();
        commands->Barrier(
            ResourceBarrier::CreateTextureBarrier(depth, ResourceState::DepthWrite, ResourceState::DepthRead));
        commands->Barrier(
            ResourceBarrier::CreateTextureBarrier(colour, ResourceState::Undefined, ResourceState::RenderTarget));
        if (samples > 1)
            commands->Barrier(ResourceBarrier::CreateTextureBarrier(resolved, ResourceState::Undefined,
                                                                     ResourceState::RenderTarget));
        RenderPassDesc pass{};
        pass.colorTargetCount = 1;
        pass.colorTargets[0] = colour;
        if (samples > 1)
            pass.resolveColorTargets[0] = resolved;
        pass.clearColorValue[0] = ColorLinear(0.0f, 0.0f, 0.0f, 0.0f);
        pass.depthTarget = depth;
        pass.depthReadOnly = true;
        pass.clearDepth = false;
        pass.depthLoadOp = RenderPassDesc::LoadOp::Load;
        pass.depthStoreOp = RenderPassDesc::StoreOp::None;
        commands->BeginRenderPass(pass);
        commands->SetViewport(0, 0, float(kMaskProbeSize), float(kMaskProbeSize));
        commands->SetScissor(0, 0, kMaskProbeSize, kMaskProbeSize);
        commands->SetPipeline(pipelines[2]);
        commands->Draw(3);
        commands->SetPipeline(pipelines[3]);
        commands->Draw(3);
        commands->EndRenderPass();
        commands->Barrier(
            ResourceBarrier::CreateTextureBarrier(resolved, ResourceState::RenderTarget, ResourceState::CopySource));
        commands->CopyTextureToBuffer(resolved, readback, kMaskProbeSize, kMaskProbeSize);
        commands->End();
        device.ExecuteCommandLists({commands.get()});
        device.WaitForIdle();
        const auto* mapped = static_cast<const uint8_t*>(device.MapBuffer(readback));
        EXPECT_NE(mapped, nullptr);
        if (mapped)
        {
            pixels.assign(mapped, mapped + bytes);
            device.UnmapBuffer(readback);
        }
    }
    for (const PipelineHandle pipeline : pipelines)
        if (pipeline.IsValid())
            device.DestroyPipeline(pipeline);
    if (readback.IsValid()) device.DestroyBuffer(readback);
    if (samples > 1 && resolved.IsValid()) device.DestroyTexture(resolved);
    if (colour.IsValid()) device.DestroyTexture(colour);
    if (depth.IsValid()) device.DestroyTexture(depth);
    return pixels;
}
} // namespace

// Execute the adapter's actual alpha block on the GPU behind a depth prepass, at 1x and 4x: a masked
// surface that tests the prepass's coverage (Equal) leaves the same pixels as one that tests
// nearer-or-equal, edge samples included; both run the cutoff. The block is read from the staged adapter.
TEST(ForwardAdapterAlphaReadback, AMaskTestingThePrepassCoverageDrawsTheSamePixelsAsNearerOrEqual)
{
    const fs::path adapter = GameEngine::Rendering::Tests::GetAdapterShaderDir() / "Adapters/adapter_forward.glsl";
    std::ifstream input(adapter, std::ios::binary);
    ASSERT_TRUE(input.good()) << PathToUtf8(adapter);
    const std::string source{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    const size_t begin = source.find("    float alpha = outputAlpha;");
    ASSERT_NE(begin, std::string::npos);
    const size_t end = source.find("#ifdef GE_LOD_CROSSFADE", begin);
    ASSERT_NE(end, std::string::npos);
    const std::string alphaBlock = source.substr(begin, end - begin);

    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableSwapchain = false;
    desc.enableDynamicRendering = true;
    desc.enableDebugLayer = true;
    auto device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";
    if (!device->GetValidationStats().Enabled)
    {
        device->Shutdown();
        GTEST_SKIP() << "Vulkan validation layer unavailable";
    }
    const fs::path cache = MakeTempCacheRoot();
    const fs::path adapterDir = adapter.parent_path();
    const std::string maskBody = std::string("void main()\n{\n    float outputAlpha = ProbeAlpha();\n") + alphaBlock;
    const std::string colourHead = std::string("#version 450\nlayout(location = 0) out vec4 color;\n") + kMaskProbeAlpha;
    MaskProbePrograms programs{};
    const bool compiled =
        CompileMaskProbeProgram(cache, adapterDir, kMaskProbeBackgroundVs, "#version 450\nvoid main() {}\n", {},
                                programs.BackgroundDepth) &&
        CompileMaskProbeProgram(cache, adapterDir, kMaskProbeBackgroundVs,
                                "#version 450\nlayout(location = 0) out vec4 color;\n"
                                "void main() { color = vec4(0, 1, 0, 1); }\n",
                                {}, programs.BackgroundColour) &&
        CompileMaskProbeProgram(cache, adapterDir, kMaskProbeSurfaceVs,
                                std::string("#version 450\n") + kMaskProbeAlpha + maskBody + "\n}\n", {"ALPHA_TEST"},
                                programs.MaskDepth) &&
        CompileMaskProbeProgram(cache, adapterDir, kMaskProbeSurfaceVs,
                                colourHead + maskBody + "\ncolor = vec4(1, 0, 0, alpha);\n}\n", {"ALPHA_TEST"},
                                programs.MaskColour);
    if (compiled)
    {
        for (const uint32_t samples : {1u, 4u})
        {
            SCOPED_TRACE(samples);
            const auto cutoff = DrawMaskProbe(*device, programs, samples, {true, false});
            const auto coverage = DrawMaskProbe(*device, programs, samples, {true, true});
            ASSERT_EQ(cutoff.size(), size_t(kMaskProbeSize) * kMaskProbeSize * 4);
            EXPECT_EQ(cutoff, coverage) << "the Equal test kept other samples than nearer-or-equal";
            size_t surface = 0;
            size_t background = 0;
            size_t edge = 0;
            for (size_t at = 0; at < cutoff.size(); at += 4)
            {
                surface += cutoff[at] == 255 && cutoff[at + 1] == 0;
                background += cutoff[at] == 0 && cutoff[at + 1] == 255;
                edge += cutoff[at] > 0 && cutoff[at] < 255;
            }
            EXPECT_GT(surface, 0u) << "no texel of the surface passed its cutoff";
            EXPECT_GT(background, 0u) << "the surface covered the whole target";
            if (samples > 1)
            {
                EXPECT_GT(edge, 0u) << "no partly covered pixel along the surface's edges";
            }
        }
    }
    EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    device->Shutdown();
    std::error_code ec;
    fs::remove_all(cache, ec);
}

// Execute the adapter's actual emission block on the GPU at two view exposures, as the tonemap then
// exposes it: the four stripes carry exposure weights 0, 0.5, 1 and 1, read where a surface's
// GE_SURFACE_EMISSIVE_EXPOSURE_WEIGHT reads its material lane. Weight 1 brightens with the
// exposure (physical), weight 0 reads the same at both, 0.5 follows the square root of the exposure
// (log interpolation). The block and the weight's scale are read from the staged shaders, never
// copied into this oracle; the view's exposure is the probe's constant.
TEST(ForwardAdapterEmissionReadback, ExposureWeightSetsHowFarTheEmissionFollowsTheExposure)
{
    const std::string adapter = ReadStagedShader("Adapters/adapter_forward.glsl");
    const size_t blockBegin = adapter.find("    // Emissive contribution");
    ASSERT_NE(blockBegin, std::string::npos);
    const size_t blockEnd = adapter.find("    // Alpha handling.", blockBegin);
    ASSERT_NE(blockEnd, std::string::npos);
    const std::string emissionBlock = adapter.substr(blockBegin, blockEnd - blockBegin);
    const std::string exposure = ReadStagedShader("Includes/view_exposure.glsl");
    const size_t scaleBegin = exposure.find("float GE_EmissiveExposureScale(");
    ASSERT_NE(scaleBegin, std::string::npos);
    const size_t scaleEnd = exposure.find("\n}\n", scaleBegin);
    ASSERT_NE(scaleEnd, std::string::npos);
    const std::string scaleFunction = exposure.substr(scaleBegin, scaleEnd + 3 - scaleBegin);

    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableSwapchain = false;
    desc.enableDynamicRendering = true;
    desc.enableDebugLayer = true;
    auto device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";
    if (!device->GetValidationStats().Enabled)
    {
        device->Shutdown();
        GTEST_SKIP() << "Vulkan validation layer unavailable";
    }
    constexpr float kEmission = 0.25f;
    constexpr float kStripeWeights[4] = {0.0f, 0.5f, 1.0f, 1.0f};
    const fs::path cache = MakeTempCacheRoot();
    std::vector<uint8_t> exposed[2];
    for (int view = 0; view < 2; ++view)
    {
        const float viewExposure = view == 0 ? 0.5f : 2.0f;
        SCOPED_TRACE(viewExposure);
        ShaderProgramCompileRequest request{};
        request.debugName = "ForwardAdapterEmissionProbe";
        request.cacheRoot = cache;
        request.baseDirectory = GameEngine::Rendering::Tests::GetAdapterShaderDir() / "Adapters";
        ShaderStageCompileSpec vertex{};
        vertex.stage = "vs";
        vertex.sourcePath = "emission-probe.vert";
        vertex.inlineSource = R"(#version 450
void main()
{
    const vec2 positions[3] = vec2[3](vec2(-1, -1), vec2(3, -1), vec2(-1, 3));
    gl_Position = vec4(positions[gl_VertexIndex], 0.5, 1);
}
)";
        ShaderStageCompileSpec fragment{};
        fragment.stage = "fs";
        fragment.sourcePath = "emission-probe.frag";
        fragment.inlineSource =
            "#version 450\nlayout(location=0) out vec4 color;\n"
            "float GE_ViewExposureScale() { return " + std::to_string(viewExposure) + "; }\n" + scaleFunction +
            "#define GE_EMISSION_FOLLOWS_EXPOSURE_WEIGHT\n"
            "#define GE_SURFACE_EMISSIVE_EXPOSURE_WEIGHT weights[uint(gl_FragCoord.x) / 16u]\n"
            "struct Probe { vec3 emissive; };\nvoid main() {\n"
            "const float weights[4] = float[4](" + std::to_string(kStripeWeights[0]) + ", " +
            std::to_string(kStripeWeights[1]) + ", " + std::to_string(kStripeWeights[2]) + ", " +
            std::to_string(kStripeWeights[3]) + ");\n"
            "Probe so = Probe(vec3(" + std::to_string(kEmission) + "));\n"
            "vec3 finalColor = vec3(0.0);\nfloat emissiveMultiplier = 1.0;\n" + emissionBlock +
            "color = vec4(finalColor * GE_ViewExposureScale(), 1.0);\n}\n";
        request.stages = {vertex, fragment};
        ShaderProgramCompileResult program{};
        std::string error;
        const bool compiled = ShaderCompileService::CompileProgramToCache(
            request, ShaderSourceKind::SpirV, program, &error);
        ASSERT_TRUE(compiled) << error;
        exposed[view] = DrawAdapterProbe(*device, program, false);
        ASSERT_EQ(exposed[view].size(), size_t(kProbeWidth) * kProbeHeight * 4);
    }
    for (uint32_t stripe = 0; stripe < 4; ++stripe)
    {
        SCOPED_TRACE(stripe);
        const float weight = kStripeWeights[stripe];
        const size_t at = (size_t(kProbeHeight / 2) * kProbeWidth + stripe * 16 + 8) * 4;
        // The tonemap's input: emission x exposure^weight, in 8-bit levels.
        EXPECT_NEAR(exposed[0][at], 255.0f * kEmission * std::pow(0.5f, weight), 1.0f);
        EXPECT_NEAR(exposed[1][at], 255.0f * kEmission * std::pow(2.0f, weight), 1.0f);
    }
    EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    device->Shutdown();
    std::error_code ec;
    fs::remove_all(cache, ec);
}

// A surface's light visibility (SurfaceOutput.lightVisibility) scales everything the lit model sends
// back and leaves the emission: the whole direct sum, after the last light is added, and the ambient
// light and the reflection weight through ambientMultiplier. The lit block calls the whole BRDF and
// the light lists, so it cannot run alone on the GPU as the emission and alpha blocks do; this reads
// the staged adapter's structure instead.
TEST(ForwardAdapterLightVisibility, ScalesTheDirectAndAmbientLightAndLeavesTheEmission)
{
    const fs::path path = GameEngine::Rendering::Tests::GetAdapterShaderDir() / "Adapters/adapter_forward.glsl";
    std::ifstream input(path, std::ios::binary);
    ASSERT_TRUE(input.good()) << PathToUtf8(path);
    const std::string adapter{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};

    const size_t litBegin = adapter.find("#ifdef LIGHTING_MODEL_STANDARD_PBR\n\n  #ifdef FORWARD_PLUS");
    ASSERT_NE(litBegin, std::string::npos);
    const size_t litEnd = adapter.find("#elif defined(LIGHTING_MODEL_SHADOW_ONLY)", litBegin);
    ASSERT_NE(litEnd, std::string::npos);
    const std::string lit = adapter.substr(litBegin, litEnd - litBegin);
    const size_t afterLights = lit.rfind("  #endif");
    ASSERT_NE(afterLights, std::string::npos);
    const std::string tail = lit.substr(afterLights);
    EXPECT_NE(tail.find("finalColor *= so.lightVisibility;"), std::string::npos)
        << "the direct light is no longer scaled by the surface's light visibility after every light";
    EXPECT_NE(tail.find("ambientMultiplier = so.lightVisibility;"), std::string::npos)
        << "the ambient light no longer takes the surface's light visibility";
    EXPECT_EQ(tail.find("finalColor +="), std::string::npos) << "a light is added after the visibility scale";

    const size_t ambientBegin = adapter.find("    // Ambient / environment.", litEnd);
    ASSERT_NE(ambientBegin, std::string::npos);
    const size_t ambientEnd = adapter.find("    // Emissive contribution", ambientBegin);
    ASSERT_NE(ambientEnd, std::string::npos);
    int ambientAdds = 0;
    for (size_t at = adapter.find("finalColor +=", ambientBegin); at < ambientEnd;
         at = adapter.find("finalColor +=", at + 1))
    {
        const std::string statement = adapter.substr(at, adapter.find(';', at) - at);
        EXPECT_NE(statement.find("ambientMultiplier"), std::string::npos) << statement;
        ++ambientAdds;
    }
    EXPECT_GE(ambientAdds, 3) << "the ambient paths (particle, environment, flat ambient) moved";

    int uses = 0;
    for (size_t at = adapter.find("lightVisibility"); at != std::string::npos; at = adapter.find("lightVisibility", at + 1))
        ++uses;
    EXPECT_EQ(uses, 2) << "the light visibility reaches more than the direct sum and the ambient multiplier "
                          "(the emission keeps its full value)";
}

// Execute the flags word's crossfade packing on the GPU for every fade code and three flag words: none,
// all bits (the world tag included) and a world tag over the receive-shadows bit. Each pixel packs and
// unpacks every case: the code comes back unchanged, the defined flag bits come back unchanged, and the
// dither keeps the pixels it keeps for the bare code. The packing is read from the staged include,
// never copied into this oracle.
TEST(ForwardAdapterCrossfadeReadback, TheFlagsWordCarriesEveryFadeCodeAndTheFlagBitsUnchanged)
{
    const fs::path shaders = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    std::ifstream input(shaders / "Includes/lod_crossfade.glsl", std::ios::binary);
    ASSERT_TRUE(input.good()) << PathToUtf8(shaders / "Includes/lod_crossfade.glsl");
    const std::string crossfade{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};

    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableSwapchain = false;
    desc.enableDynamicRendering = true;
    desc.enableDebugLayer = true;
    auto device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";
    if (!device->GetValidationStats().Enabled)
    {
        device->Shutdown();
        GTEST_SKIP() << "Vulkan validation layer unavailable";
    }
    // Bits 0..9 are the defined instance flags (GPUInstanceDepthClass.h).
    const std::string probe = "#version 450\n#define GE_LOD_CROSSFADE\n" + crossfade + R"(
layout(location = 0) out vec4 color;
void main()
{
    const uint kFlagWords[3] = uint[3](0u, 0xFFFFFFFFu, 0xABCD0002u);
    const uint kDefinedFlags = 0x3FFu;
    bool same = true;
    for (uint word = 0u; word < 3u; ++word)
    {
        for (uint value = 0u; value < 256u; ++value)
        {
            uint code = value << 24;
            uint packed = GE_LodFadePackVarying(kFlagWords[word], code);
            same = same && GE_LodFadeCodeOf(packed) == code;
            same = same && (packed & kDefinedFlags) == (kFlagWords[word] & kDefinedFlags);
            same = same && GE_LodCrossfadeKeep(GE_LodFadeCodeOf(packed), gl_FragCoord.xy) ==
                               GE_LodCrossfadeKeep(code, gl_FragCoord.xy);
        }
    }
    color = same ? vec4(1.0) : vec4(0.0);
}
)";
    const fs::path cache = MakeTempCacheRoot();
    ShaderProgramCompileRequest request{};
    request.debugName = "ForwardAdapterCrossfadePackingProbe";
    request.cacheRoot = cache;
    request.baseDirectory = shaders / "Adapters";
    ShaderStageCompileSpec vertex{};
    vertex.stage = "vs";
    vertex.sourcePath = "crossfade-packing-probe.vert";
    vertex.inlineSource = R"(#version 450
void main()
{
    const vec2 positions[3] = vec2[3](vec2(-1, -1), vec2(3, -1), vec2(-1, 3));
    gl_Position = vec4(positions[gl_VertexIndex], 0.5, 1);
}
)";
    ShaderStageCompileSpec fragment{};
    fragment.stage = "fs";
    fragment.sourcePath = "crossfade-packing-probe.frag";
    fragment.inlineSource = probe;
    request.stages = {vertex, fragment};
    ShaderProgramCompileResult program{};
    std::string error;
    ASSERT_TRUE(ShaderCompileService::CompileProgramToCache(request, ShaderSourceKind::SpirV, program, &error))
        << error;
    const std::vector<uint8_t> pixels = DrawAdapterProbe(*device, program, false);
    ASSERT_EQ(pixels.size(), size_t(kProbeWidth) * kProbeHeight * 4);
    size_t same = 0;
    for (size_t at = 0; at < pixels.size(); at += 4)
        same += pixels[at] == 255;
    EXPECT_EQ(same, size_t(kProbeWidth) * kProbeHeight) << "a packed flags word lost its fade code or a flag bit";
    EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    device->Shutdown();
    std::error_code ec;
    fs::remove_all(cache, ec);
}

// A graph that leaves its Normal unwired shades with the interpolated normal of the fragment, as a hand-written
// surface that writes no normal does. The probe runs the staged surface_io.glsl, the adapter's own lines around
// its EvaluateSurface call and the compiled graph body; each 16-pixel stripe gives the surface input a different
// normal, and the colour is the shading normal that comes out, encoded as n * 0.5 + 0.5. Alpha is 1 where the
// coat normal starts equal to it.
TEST(ForwardAdapterNormalReadback, AGraphWithItsNormalUnwiredShadesWithTheInterpolatedNormal)
{
    using namespace GameEngine::ShaderGraph;
    SgGraphDocument graph;
    graph.GraphName = "UnwiredNormalProbe";
    graph.Nodes.push_back({"in", "EngineInput", 0.f, 0.f, {}});
    graph.Nodes.push_back({"out", "SurfaceOutput", 200.f, 0.f, {}});
    graph.Edges.push_back({"in", "WorldPosition", "out", "BaseColor"});
    SgNodeLibraryIndex library;
    RegisterPseudoNodes(library);
    const SgCompileResult compiled = SgGraphCompiler::Compile(graph, library);
    ASSERT_TRUE(compiled.Success) << (compiled.Errors.empty() ? "" : compiled.Errors.front().Message);
    ASSERT_EQ(compiled.Body.find("normalWS ="), std::string::npos) << compiled.Body;

    const std::string surfaceIo = ReadStagedShader("Includes/surface_io.glsl");
    const std::string adapter = ReadStagedShader("Adapters/adapter_forward.glsl");
    ASSERT_FALSE(surfaceIo.empty());
    const size_t callBegin = adapter.find("    // Call user surface shader.");
    ASSERT_NE(callBegin, std::string::npos) << "adapter_forward.glsl no longer marks its EvaluateSurface call";
    const std::string call = "SurfaceOutput so = EvaluateSurface(si);";
    const size_t callEnd = adapter.find(call, callBegin);
    ASSERT_NE(callEnd, std::string::npos);
    const std::string adapterCall = adapter.substr(callBegin, callEnd + call.size() - callBegin);

    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableSwapchain = false;
    desc.enableDynamicRendering = true;
    desc.enableDebugLayer = true;
    auto device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No Vulkan device available";
    if (!device->GetValidationStats().Enabled)
    {
        device->Shutdown();
        GTEST_SKIP() << "Vulkan validation layer unavailable";
    }
    const std::string probe = "#version 450\n" + surfaceIo + compiled.Body + R"(
layout(location = 0) out vec4 color;
void main()
{
    SurfaceInput si = DefaultSurfaceInput();
    uint stripe = uint(gl_FragCoord.x) / 16u;
    si.normalWS = stripe == 0u ? vec3(1.0, 0.0, 0.0)
                : stripe == 1u ? vec3(0.0, 0.0, 1.0)
                : stripe == 2u ? vec3(0.0, 0.6, 0.8)
                               : vec3(-1.0, 0.0, 0.0);
)" + adapterCall + R"(
    color = vec4(normalize(so.normalWS) * 0.5 + 0.5, so.coatNormalWS == so.normalWS ? 1.0 : 0.0);
}
)";
    const fs::path cache = MakeTempCacheRoot();
    ShaderProgramCompileRequest request{};
    request.debugName = "ForwardAdapterNormalProbe";
    request.cacheRoot = cache;
    request.baseDirectory = GameEngine::Rendering::Tests::GetAdapterShaderDir() / "Adapters";
    ShaderStageCompileSpec vertex{};
    vertex.stage = "vs";
    vertex.sourcePath = "normal-probe.vert";
    vertex.inlineSource = R"(#version 450
void main()
{
    const vec2 positions[3] = vec2[3](vec2(-1, -1), vec2(3, -1), vec2(-1, 3));
    gl_Position = vec4(positions[gl_VertexIndex], 0.5, 1);
}
)";
    ShaderStageCompileSpec fragment{};
    fragment.stage = "fs";
    fragment.sourcePath = "normal-probe.frag";
    fragment.inlineSource = probe;
    request.stages = {vertex, fragment};
    ShaderProgramCompileResult program{};
    std::string error;
    ASSERT_TRUE(ShaderCompileService::CompileProgramToCache(request, ShaderSourceKind::SpirV, program, &error))
        << error;
    const std::vector<uint8_t> pixels = DrawAdapterProbe(*device, program, false);
    ASSERT_EQ(pixels.size(), size_t(kProbeWidth) * kProbeHeight * 4);

    constexpr int kExpected[4][3] = {{255, 128, 128}, {128, 128, 255}, {128, 204, 230}, {0, 128, 128}};
    constexpr int kTolerance = 2;
    for (uint32_t stripe = 0; stripe < 4; ++stripe)
    {
        const size_t at = (size_t(kProbeHeight / 2) * kProbeWidth + stripe * 16 + 8) * 4;
        for (int channel = 0; channel < 3; ++channel)
            EXPECT_NEAR(pixels[at + channel], kExpected[stripe][channel], kTolerance)
                << "stripe " << stripe << " channel " << channel << ": the shading normal is not the surface input's";
        EXPECT_EQ(pixels[at + 3], 255) << "stripe " << stripe << ": the coat normal does not start as the normal";
    }
    EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    device->Shutdown();
    std::error_code ec;
    fs::remove_all(cache, ec);
}

// The far form's surface (Surfaces/impostor.glsl, its own vertex modifier) compiles in the variants that the far form
// draws: the base program of its material, the bake's capture, the camera view's lit colour pass that writes its depth,
// and the directional cascade head. Its camera reads are the camera block's fields.
TEST(ForwardAdapterVariantCompile, TheImpostorSurfaceCompilesInEachVariantTheFarFormDraws)
{
    MaterialDocument doc{};
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/impostor.glsl";
    doc.vertexModifier = "Surfaces/impostor.glsl";
    doc.alphaMode = MaterialAlphaMode::Mask;
    const struct
    {
        const char* Name;
        MaterialKeyword Keywords;
    } variants[] = {
        {"base", MaterialKeyword::None},
        {"capture", MaterialKeyword::SurfaceCapture},
        {"lit colour pass", kWorldDrawBase | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows |
                                MaterialKeyword::IBL | MaterialKeyword::ParallaxDepthOffset},
        {"directional cascade", kWorldDrawBase | MaterialKeyword::DepthOnlyFragment |
                                    MaterialKeyword::ParallaxDepthOffset | MaterialKeyword::DirectionalCascade},
    };
    for (const auto& variant : variants)
    {
        SCOPED_TRACE(variant.Name);
        const MaterialBuildResult result =
            BuildDocument(doc, variant.Keywords | MaterialKeyword::SurfaceShadesAlongRay);
        SKIP_WITHOUT_SHADERC(result);
        ExpectBuildSucceeded(result);
    }
}
