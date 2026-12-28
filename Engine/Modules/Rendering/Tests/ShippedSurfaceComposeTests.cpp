// The shipped default materials (Unlit White (M0), Shadow Only, World Debug)
// all author Surfaces/unlit_solid.glsl. That surface must compose + compile
// through the real pipeline (compose + shaderc to SPIR-V): a contract
// violation in shipped content fails those materials at every editor boot and
// buries the author's own errors under engine rows in the Shader Errors panel.

#include <gtest/gtest.h>

#include "Rendering/Core/Device.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "FragmentDiscardOrder.h"
#include "ScopedCompatShaderProfile.h"
#include "Source/Materials/Shader/SpirvInstructions.h"
#include "StagedTestPaths.h"
#include "TerrainGrass/GrassMaterialKeywords.h"
#include "TestUtils.h"

#if defined(__APPLE__)
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "Source/Metal/MetalShaderTranslator.h"
#endif

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{
namespace fs = std::filesystem;

fs::path MakeTempCacheRoot()
{
    static std::atomic<uint32_t> counter{0};
    return fs::temp_directory_path() /
           ("ge_shipped_surface_" +
            std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "_" +
            std::to_string(counter.fetch_add(1)));
}

std::string ReadWholeFile(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// A surface names itself and resolves "Includes/..." against the shader ROOT, not against its own
// directory, so composing one out of its module source tree needs a root shaped like the staged
// Assets/Shaders mount: the module's shaders under `mountName`, the engine Includes beside them.
bool StageShaderRoot(const fs::path& moduleShaders, const std::string& mountName,
                     const fs::path& shaderRoot, std::vector<std::string>& errors)
{
    std::error_code ec;
    fs::create_directories(shaderRoot, ec);
    fs::copy(moduleShaders, shaderRoot / mountName, fs::copy_options::recursive, ec);
    if (ec)
    {
        errors.push_back("staging " + mountName + " shaders: " + ec.message());
        return false;
    }
    fs::copy(GameEngine::Rendering::Tests::GetAdapterShaderDir() / "Includes",
             shaderRoot / "Includes", fs::copy_options::recursive, ec);
    if (ec)
    {
        errors.push_back("staging shader includes: " + ec.message());
        return false;
    }
    return true;
}

} // namespace

// Mirrors Engine/Assets/Materials/UnlitWhite.material (World Debug and Shadow Only
// author the same surface).
TEST(ShippedSurfaceCompose, UnlitSolidComposesThroughRealPipeline)
{
    const fs::path materialsDir = TestPaths::StagedEngineAssetsDir() / "Materials";
    const fs::path shadersDir = TestPaths::StagedRenderingShadersDir();
    ASSERT_TRUE(fs::exists(shadersDir / "Surfaces" / "unlit_solid.glsl"))
        << "shipped surface not found under " << shadersDir.string();

    MaterialDocument doc{};
    doc.materialName = "Unlit White (M0)";
    doc.lightingModel = "Unlit";
    doc.surfaceShader = "Surfaces/unlit_solid.glsl";
    doc.properties["baseColor"] = std::vector<float>{1.0f, 1.0f, 1.0f, 1.0f};

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    ctx.CacheRoot = MakeTempCacheRoot();

    const auto result = BuildMaterialToShaderPackage(doc, materialsDir / "UnlitWhite.material",
                                                     "UnlitWhite", ctx, ShaderSourceKind::SpirV, MaterialKeyword::Instanced);

    std::error_code ec;
    fs::remove_all(ctx.CacheRoot, ec);

    for (const auto& e : result.errors)
    {
        if (e.find("shaderc is not available") != std::string::npos)
            GTEST_SKIP() << "shaderc not built into this target";
        ADD_FAILURE() << "Build error: " << e;
    }
    ASSERT_TRUE(result.success);
    ASSERT_NE(result.package, nullptr);
    EXPECT_FALSE(result.package->stageBytes.at("vs").empty());
    EXPECT_FALSE(result.package->stageBytes.at("fs").empty());
}

// The CBT terrain surface, composed and compiled through the real pipeline.
//
// It reaches no shipped-asset scan: CBTRenderFeature::EnsureMaterial builds its MaterialDocument in
// C++, so nothing on disk names cbt_surface.glsl and no other suite compiles it. That left the
// engine's largest surface shader with a GLSL syntax/semantic gate of "launch the editor and see" —
// a terrain that fails to compile renders as the fallback material, which reads as a content
// problem rather than a broken shader.
//
// The document below MIRRORS CBTRenderFeature::EnsureMaterial; keep the two in step.
struct CbtComposeOutcome
{
    bool shadercMissing = false;
    bool blendWidthForced = false; // the staged copy really was rewritten (see below)
    bool success = false;
    bool vsEmpty = true;
    bool fsEmpty = true;
    std::vector<uint8_t> fsSpv;
    std::vector<std::string> errors;
};

// forcedBlendMaterials > 0 rewrites CBT_MAX_BLEND_MATERIALS in the STAGED COPY of the shared width
// include before compiling, which is how a blend width other than the shipped one is proven to
// build without editing anything in the tree. 0 compiles the source exactly as it ships.
// `viewKeywords` are added to the world pass's keywords (a view's sky light keyword).
CbtComposeOutcome ComposeCbtTerrainSurface(int forcedBlendMaterials, MaterialKeyword viewKeywords)
{
    CbtComposeOutcome out;
    const fs::path cbtShaders = fs::path(CBT_SHADER_SOURCE_DIR);
    if (!fs::exists(cbtShaders / "cbt_surface.glsl"))
    {
        out.errors.push_back("cbt_surface.glsl not found under " + cbtShaders.string());
        return out;
    }

    const fs::path shaderRoot = MakeTempCacheRoot() / "Shaders";
    if (!StageShaderRoot(cbtShaders, "CBT", shaderRoot, out.errors))
        return out;
    std::error_code ec;

    if (forcedBlendMaterials > 0)
    {
        // The width lives in the shared include both terrain surfaces take, not in the surface —
        // rewriting the surface here would silently match nothing and compile the shipped width.
        const fs::path staged = shaderRoot / "Includes" / "terrain_blend_width.glsl";
        const std::regex define(R"(#define[ \t]+CBT_MAX_BLEND_MATERIALS[ \t]+\d+)");
        const std::string src = ReadWholeFile(staged);
        // Reported rather than assumed: a pattern miss would compile the SHIPPED width and report
        // the result as the forced one — a gate that passes without ever testing what it claims.
        out.blendWidthForced = std::regex_search(src, define);
        if (out.blendWidthForced)
        {
            std::ofstream(staged, std::ios::binary | std::ios::trunc)
                << std::regex_replace(src, define,
                                      "#define CBT_MAX_BLEND_MATERIALS " +
                                          std::to_string(forcedBlendMaterials));
        }
    }

    MaterialDocument doc{};
    doc.materialName = "CBTTerrain/Default";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "CBT/cbt_surface.glsl";
    doc.vertexModifier = "CBT/cbt_vertex_modifier.glsl";
    doc.customVertexShader = true;
    doc.doubleSided = true;
    doc.alphaMode = MaterialAlphaMode::Opaque;

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    ctx.PackageShaderDirs = {shaderRoot};
    ctx.CacheRoot = MakeTempCacheRoot();

    const auto result = BuildMaterialToShaderPackage(
        doc, shaderRoot / "CBTTerrain.material", "CBTTerrain", ctx, ShaderSourceKind::SpirV,
        MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | MaterialKeyword::IBL |
            MaterialKeyword::SurfaceInputsAtPixelCenter | viewKeywords);

    fs::remove_all(ctx.CacheRoot, ec);
    fs::remove_all(shaderRoot.parent_path(), ec);

    for (const auto& e : result.errors)
    {
        if (e.find("shaderc is not available") != std::string::npos)
        {
            out.shadercMissing = true;
            return out;
        }
        out.errors.push_back(e);
    }
    out.success = result.success && result.package != nullptr;
    if (result.package != nullptr)
    {
        out.vsEmpty = result.package->stageBytes.at("vs").empty();
        out.fsEmpty = result.package->stageBytes.at("fs").empty();
        out.fsSpv = result.package->stageBytes.at("fs");
    }
    return out;
}

TEST(ShippedSurfaceCompose, CbtTerrainSurfaceComposesThroughRealPipeline)
{
    const CbtComposeOutcome out = ComposeCbtTerrainSurface(0, MaterialKeyword::None);
    if (out.shadercMissing)
        GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : out.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(out.success);
    EXPECT_FALSE(out.vsEmpty);
    EXPECT_FALSE(out.fsEmpty);
}

// The terrain's lit shape in the compatibility profile, the one a web-class device draws. Outside this gate only a
// prepass head compiles that profile, and a prepass head holds no lit fragment.
TEST(ShippedSurfaceCompose, CbtTerrainSurfaceComposesInTheCompatProfile)
{
    CbtComposeOutcome out;
    {
        const TestSupport::ScopedCompatShaderProfile compat;
        out = ComposeCbtTerrainSurface(0, MaterialKeyword::None);
    }
    if (out.shadercMissing)
        GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : out.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(out.success);
    EXPECT_FALSE(out.vsEmpty);
    EXPECT_FALSE(out.fsEmpty);
}

// A spherical planet's view that the sky light rule keeps on the plain light draws the terrain without
// SkyLightSphere: that fragment holds none of the planet light (the turn, the table rows, the table), whose
// work is the price the rule avoids. The planet light variant holds all three.
TEST(ShippedSurfaceCompose, CbtTerrainPlainLightHoldsNoPlanetLight)
{
    const CbtComposeOutcome plain = ComposeCbtTerrainSurface(0, MaterialKeyword::None);
    if (plain.shadercMissing)
        GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : plain.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(plain.success);
    const CbtComposeOutcome planet = ComposeCbtTerrainSurface(0, MaterialKeyword::SkyLightSphere);
    for (const auto& e : planet.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(planet.success);
    for (const std::string name : {"GE_SkyLightToCube", "GE_SkyLightTableRow", "skyLightIrradiance"})
    {
        EXPECT_EQ(std::search(plain.fsSpv.begin(), plain.fsSpv.end(), name.begin(), name.end()),
                  plain.fsSpv.end())
            << "the plain light compiles " << name;
        EXPECT_NE(std::search(planet.fsSpv.begin(), planet.fsSpv.end(), name.begin(), name.end()),
                  planet.fsSpv.end())
            << "the planet light lost " << name;
    }
}

// CBT_MAX_BLEND_MATERIALS is a tuning knob, and a knob only ever compiled at its shipped value is
// decorative: the selection loop is bounded by it, so a width nobody has built at can fail to
// compile the moment someone tunes it — in the editor, as a terrain that silently falls back to the
// error material. Compile the widths a tuner would actually reach for.
//
// 4 is the documented escape hatch (selection disabled, every channel above the floor blends), so
// this also holds that claim in the shader's own comment to something executable.
TEST(ShippedSurfaceCompose, CbtTerrainSurfaceComposesAtEveryBlendWidth)
{
    for (const int blendMaterials : {2, 3, 4})
    {
        const CbtComposeOutcome out = ComposeCbtTerrainSurface(blendMaterials, MaterialKeyword::None);
        if (out.shadercMissing)
            GTEST_SKIP() << "shaderc not built into this target";
        EXPECT_TRUE(out.blendWidthForced)
            << "K=" << blendMaterials
            << ": no CBT_MAX_BLEND_MATERIALS define found in the staged shader, so this compiled "
               "the shipped width instead of the one under test";
        for (const auto& e : out.errors)
            ADD_FAILURE() << "K=" << blendMaterials << " build error: " << e;
        EXPECT_TRUE(out.success) << "K=" << blendMaterials;
        EXPECT_FALSE(out.fsEmpty) << "K=" << blendMaterials;
    }
}

// The terrain grass surface, composed and compiled through the real pipeline.
//
// Same blind spot the CBT gate above closes, and for the same reason: TerrainGrassRenderFeature
// builds its MaterialDocument in C++, so no shipped .material names terrain_grass_surface.glsl and
// no asset scan reaches it. A GLSL error there falls back to the error material at runtime, which
// reads as missing grass rather than as a broken shader.
//
// It earns its own gate rather than riding the CBT one because the two surfaces are separate
// translation units that only share an include: the ground compiling proves nothing about whether
// the grass surface's own declarations agree with what that include expects of them — which is
// exactly the seam this suite should hold, now that the blend resolve crosses it.
//
// The document below MIRRORS TerrainGrassRenderFeature::EnsureMaterial; keep the two in step.
struct GrassComposeOutcome
{
    bool shadercMissing = false;
    bool success = false;
    bool vsEmpty = true;
    bool fsEmpty = true;
    std::vector<uint8_t> fsSpv;
    std::vector<std::string> errors;
};

// --- Fragment-kill scan over compiled SPIR-V ---------------------------------------------------
//
// A discard is a STATIC property of a fragment module. The hardware cannot retire the depth test
// ahead of a shader that might still kill the fragment, so a kill that is never TAKEN at runtime
// costs early-Z exactly as much as one that is: branching around it buys nothing back. That makes
// the compiled module — not the GLSL source, and not the runtime branch — the only place a
// "this variant earns early-Z" claim can be settled.
constexpr uint32_t kSpvDecorationNoContraction = 42u; // a `precise` operation

struct SpvFragmentScan
{
    bool Valid = false;            // the module parsed as SPIR-V from magic to last instruction
    bool HasKill = false;          // ... and carried a discard
    bool HasPrecise = false;       // ... and decorated an operation NoContraction
    std::string Error;
};

struct FragmentScanCollector
{
    SpvFragmentScan Scan;

    bool Visit(uint32_t opcode, std::span<const uint32_t> operands)
    {
        if (GameEngine::Rendering::Tests::IsDiscard(opcode))
            Scan.HasKill = true;
        if (opcode == Spirv::kOpDecorate && operands.size() >= 2u && operands[1] == kSpvDecorationNoContraction)
            Scan.HasPrecise = true;
        return true;
    }
};

// Walks the instruction stream rather than searching raw bytes: an opcode's numeric value can
// occur inside a literal, a result id or a debug string, and a substring hit on one of those would
// be a false positive reported as "the discard is still compiled in".
//
// Valid is reported separately from HasKill on purpose. A scanner that failed to parse would
// otherwise answer "no kill found" and turn the absence gate green without having looked — the
// exact false instrument this gate exists to rule out.
SpvFragmentScan ScanFragmentModule(const std::vector<uint8_t>& spv)
{
    FragmentScanCollector collector;
    const std::optional<std::vector<uint32_t>> words = ReadSpirvWords(spv);
    if (!words)
    {
        collector.Scan.Error = "not a SPIR-V module (" + std::to_string(spv.size()) + " bytes)";
        return collector.Scan;
    }
    const bool wellFormed =
        ForEachSpirvInstruction(*words, [&collector](uint32_t opcode, std::span<const uint32_t> operands) {
            return collector.Visit(opcode, operands);
        });
    if (!wellFormed)
    {
        collector.Scan.Error = "malformed instruction stream";
        return collector.Scan;
    }
    collector.Scan.Valid = true;
    return collector.Scan;
}

// SPIRV-Cross turns a precise operation into a helper marked [[clang::optnone]]. Metal cannot inline it,
// and on Apple GPUs a fragment with a call costs many times more under MSAA. The parallax relief-depth
// fragments (parallax_depth.glsl) keep `precise` on purpose.
TEST(ShippedSurfaceCompose, CbtTerrainFragmentCompilesToMetalWithoutAFunctionCall)
{
    const CbtComposeOutcome out = ComposeCbtTerrainSurface(0, MaterialKeyword::None);
    if (out.shadercMissing)
        GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : out.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(out.success);
    const SpvFragmentScan scan = ScanFragmentModule(out.fsSpv);
    ASSERT_TRUE(scan.Valid) << "could not parse the fragment module: " << scan.Error;
    EXPECT_FALSE(scan.HasPrecise) << "a function the CBT terrain fragment calls uses `precise`; keep it out of "
                                     "the fragment stage with #if !defined(GE_STAGE_FRAGMENT)";
#if defined(__APPLE__)
    // Translate as a pipeline does: with the set layouts the material builder makes from the reflection.
    StageReflectionResult reflected{};
    std::string reflectError;
    ASSERT_TRUE(ReflectSpirv(ShaderStageKind::Fragment, reinterpret_cast<const uint32_t*>(out.fsSpv.data()),
                             out.fsSpv.size() / 4u, ReflectionOptions{}, reflected, &reflectError))
        << reflectError;
    const std::vector<DescriptorSetLayoutDesc> layouts = MaterialBuilder::BuildSetLayouts(MergeStages({reflected}));
    std::vector<const DescriptorSetLayoutDesc*> layoutPointers;
    for (const DescriptorSetLayoutDesc& layout : layouts)
        layoutPointers.push_back(&layout);
    const MetalShaderTranslation translation =
        TranslateSpirvToMsl(out.fsSpv, MetalShaderStage::Fragment, layoutPointers, nullptr);
    ASSERT_TRUE(translation.Success) << "translation error: " << translation.Error;
    EXPECT_EQ(translation.Msl.find("optnone"), std::string::npos)
        << "the CBT terrain fragment's MSL has a helper that Metal cannot inline";
    EXPECT_EQ(translation.Msl.find("noinline"), std::string::npos)
        << "the CBT terrain fragment's MSL has a function that Metal must not inline";
#endif
}

// withVertexModifier = false composes the SURFACE alone. That is not the shipped document, and it
// is the only way to reach the fragment stage while the vertex defect above stands: the composer
// compiles vs first and bails, so a full-document gate cannot see a fragment-side error at all.
//
// userKeyword/alphaMode select which of the shipped grass documents is mirrored: the Blend
// default (nullptr keyword), or the GRASS_DITHER / GRASS_A2C Opaque documents — each compiles a
// different surface alpha path, so each needs its own gate.
GrassComposeOutcome ComposeTerrainGrassSurface(bool withVertexModifier, const char* userKeyword,
                                               MaterialAlphaMode alphaMode,
                                               MaterialKeyword keywords = TerrainGrass::kGrassMaterialKeywords)
{
    GrassComposeOutcome out;
    const fs::path grassShaders = fs::path(TERRAIN_GRASS_SHADER_SOURCE_DIR);
    if (!fs::exists(grassShaders / "terrain_grass_surface.glsl"))
    {
        out.errors.push_back("terrain_grass_surface.glsl not found under " + grassShaders.string());
        return out;
    }

    // The surface names itself "TerrainGrass/terrain_grass_surface.glsl", so the module's shader
    // directory mounts under that name — the same shape Apps/Editor stages it at.
    const fs::path shaderRoot = MakeTempCacheRoot() / "Shaders";
    if (!StageShaderRoot(grassShaders, "TerrainGrass", shaderRoot, out.errors))
        return out;

    // The surface resolves the ground splat through TerrainGrass/grass_surface_pages.glsl, which
    // reads through CBT/cbt_atlas.glsl, so the CBT mount has to be staged beside the grass one, exactly
    // as Apps/Editor stages both under Assets/Shaders. Without it this gate would fail on a missing
    // include and report it as a broken shader.
    {
        std::error_code cbtEc;
        fs::copy(fs::path(CBT_SHADER_SOURCE_DIR), shaderRoot / "CBT",
                 fs::copy_options::recursive, cbtEc);
        if (cbtEc)
        {
            out.errors.push_back("staging CBT shaders: " + cbtEc.message());
            return out;
        }
    }

    MaterialDocument doc{};
    doc.materialName = "Terrain/Grass";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "TerrainGrass/terrain_grass_surface.glsl";
    if (withVertexModifier)
        doc.vertexModifier = "TerrainGrass/terrain_grass_vertex_modifier.glsl";
    doc.alphaMode = alphaMode;
    doc.doubleSided = true;
    doc.properties["roughness"] = 0.9f;
    if (userKeyword)
        doc.keywords = {userKeyword};

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    ctx.PackageShaderDirs = {shaderRoot};
    ctx.CacheRoot = MakeTempCacheRoot();

    if (!withVertexModifier)
        keywords = keywords & ~MaterialKeyword::ProceduralVertexOutput;

    const auto result = BuildMaterialToShaderPackage(
        doc, shaderRoot / "TerrainGrass.material", "TerrainGrass", ctx, ShaderSourceKind::SpirV, keywords);

    std::error_code ec;
    fs::remove_all(ctx.CacheRoot, ec);
    fs::remove_all(shaderRoot.parent_path(), ec);

    for (const auto& e : result.errors)
    {
        if (e.find("shaderc is not available") != std::string::npos)
        {
            out.shadercMissing = true;
            return out;
        }
        out.errors.push_back(e);
    }
    out.success = result.success && result.package != nullptr;
    if (result.package != nullptr)
    {
        out.vsEmpty = result.package->stageBytes.at("vs").empty();
        const auto& fsSpv = result.package->stageBytes.at("fs");
        out.fsEmpty = fsSpv.empty();
        out.fsSpv = fsSpv; // the package dies with `result`; the kill scan runs on this copy
    }
    return out;
}

// Compile the surface alone so vertex errors cannot hide fragment errors.
TEST(ShippedSurfaceCompose, TerrainGrassSurfaceFragmentComposesThroughRealPipeline)
{
    const GrassComposeOutcome out = ComposeTerrainGrassSurface(
        /*withVertexModifier=*/false, /*userKeyword=*/nullptr, MaterialAlphaMode::Blend);
    if (out.shadercMissing)
        GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : out.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(out.success);
    EXPECT_FALSE(out.fsEmpty) << "the grass surface produced no fragment SPIR-V";
}

TEST(ShippedSurfaceCompose, TerrainGrassFragmentAlsoCompilesWithoutDiffuseTransmission)
{
    const GrassComposeOutcome out = ComposeTerrainGrassSurface(
        /*withVertexModifier=*/false, /*userKeyword=*/nullptr, MaterialAlphaMode::Blend,
        TerrainGrass::kGrassMaterialKeywords & ~MaterialKeyword::DiffuseTransmission);
    if (out.shadercMissing)
        GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& error : out.errors)
        ADD_FAILURE() << "Build error: " << error;
    ASSERT_TRUE(out.success);
    EXPECT_FALSE(out.fsEmpty);
}

// The dither-mode grass documents (TerrainGrassRenderFeature registers them beside the Blend
// one): each user keyword compiles a different surface alpha path — GRASS_DITHER's screen-door
// discard and GRASS_A2C's coverage alpha — so each path gets its own fragment gate.
TEST(ShippedSurfaceCompose, TerrainGrassDitherSurfaceFragmentComposesThroughRealPipeline)
{
    const GrassComposeOutcome out = ComposeTerrainGrassSurface(
        /*withVertexModifier=*/false, "GRASS_DITHER", MaterialAlphaMode::Opaque);
    if (out.shadercMissing)
        GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : out.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(out.success);
    EXPECT_FALSE(out.fsEmpty) << "the dither grass surface produced no fragment SPIR-V";
}

TEST(ShippedSurfaceCompose, TerrainGrassA2CSurfaceFragmentComposesThroughRealPipeline)
{
    const GrassComposeOutcome out = ComposeTerrainGrassSurface(
        /*withVertexModifier=*/false, "GRASS_A2C", MaterialAlphaMode::Opaque);
    if (out.shadercMissing)
        GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : out.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(out.success);
    EXPECT_FALSE(out.fsEmpty) << "the A2C grass surface produced no fragment SPIR-V";
}

// --- Early-Z: the opaque variant must compile no fragment kill at all --------------------------

// GRASS_OPAQUE exists for exactly one reason, and it is this assertion. A fragment module that
// carries a kill is put on late depth testing whether or not the kill is reachable, so the
// runtime-gated card cutout cost early-Z in every variant while it was compiled unconditionally —
// including the opaque one, where it is unreachable by construction (the mode is only resolved
// when no active grass row carries soft alpha, which leaves textureAlpha at 1.0 and no cutoff in
// [0,1] can exceed it). Only the instruction's ABSENCE restores early-Z, so only the compiled
// module can settle the claim; the GLSL source and the runtime branch both read the same either way.
TEST(ShippedSurfaceCompose, TerrainGrassOpaqueSurfaceCompilesNoFragmentKill)
{
    const GrassComposeOutcome out = ComposeTerrainGrassSurface(
        /*withVertexModifier=*/false, "GRASS_OPAQUE", MaterialAlphaMode::Opaque);
    if (out.shadercMissing)
        GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : out.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(out.success);
    ASSERT_FALSE(out.fsEmpty) << "the opaque grass surface produced no fragment SPIR-V";

    const SpvFragmentScan scan = ScanFragmentModule(out.fsSpv);
    ASSERT_TRUE(scan.Valid) << "could not parse the fragment module: " << scan.Error;
    EXPECT_FALSE(scan.HasKill)
        << "the GRASS_OPAQUE fragment module still carries a discard, so the "
           "hardware keeps it on late-Z and the opaque draw mode earns no early-Z";
}

// The positive control for the gate above, and what keeps it from being vacuous: the SAME compose
// harness and the SAME scanner over the keyword-free variant, whose only discard is the card
// cutout that GRASS_OPAQUE compiles out. If the scanner stopped recognising a kill, or the harness
// stopped applying user keywords at all, this test fails — where the absence gate above would
// quietly pass.
TEST(ShippedSurfaceCompose, TerrainGrassDefaultSurfaceStillCompilesTheCardCutoutKill)
{
    const GrassComposeOutcome out = ComposeTerrainGrassSurface(
        /*withVertexModifier=*/false, /*userKeyword=*/nullptr, MaterialAlphaMode::Blend);
    if (out.shadercMissing)
        GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : out.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(out.success);
    ASSERT_FALSE(out.fsEmpty) << "the default grass surface produced no fragment SPIR-V";

    const SpvFragmentScan scan = ScanFragmentModule(out.fsSpv);
    ASSERT_TRUE(scan.Valid) << "could not parse the fragment module: " << scan.Error;
    EXPECT_TRUE(scan.HasKill)
        << "the keyword-free grass surface compiled no fragment kill: either the card cutout has "
           "left every variant, or this scan is not detecting one";
}

// A discard is another instruction in each SPIR-V target, and a device made earlier in the process sets the target of
// every later compile. The scan finds the card cutout in both targets and no kill in the opaque surface.
TEST(ShippedSurfaceCompose, TheGrassCutoutIsFoundInBothSpirvTargets)
{
    using Target = ShaderCompileService::SpirvTarget;
    for (const Target target : {Target::Spirv_1_5, Target::Spirv_1_6})
    {
        SCOPED_TRACE(target == Target::Spirv_1_6 ? "SPIR-V 1.6" : "SPIR-V 1.5");
        const Target previous = ShaderCompileService::MaxSupportedSpirv();
        ShaderCompileService::SetMaxSupportedSpirv(target);
        const GrassComposeOutcome cutout = ComposeTerrainGrassSurface(false, nullptr, MaterialAlphaMode::Blend);
        const GrassComposeOutcome opaque =
            ComposeTerrainGrassSurface(false, "GRASS_OPAQUE", MaterialAlphaMode::Opaque);
        ShaderCompileService::SetMaxSupportedSpirv(previous);
        if (cutout.shadercMissing)
            GTEST_SKIP() << "shaderc not built into this target";
        ASSERT_TRUE(cutout.success && opaque.success);
        const SpvFragmentScan cutoutScan = ScanFragmentModule(cutout.fsSpv);
        const SpvFragmentScan opaqueScan = ScanFragmentModule(opaque.fsSpv);
        ASSERT_TRUE(cutoutScan.Valid && opaqueScan.Valid) << cutoutScan.Error << opaqueScan.Error;
        EXPECT_TRUE(cutoutScan.HasKill);
        EXPECT_FALSE(opaqueScan.HasKill);
    }
}

// The shipped document, vertex modifier included — the variant TerrainGrassRenderFeature actually
// registers. This is the only suite that compiles the shipped grass vertex modifier, so any compose
// or compile error is a failure: the modifier reads its wind phase from inst.deformationTimeSeconds,
// which adapter_vertex.glsl stamps from the LightUBO it declares for both modifier forms, so the
// extended form it composes as can reach it.
TEST(ShippedSurfaceCompose, TerrainGrassMaterialComposesThroughRealPipeline)
{
    const GrassComposeOutcome out = ComposeTerrainGrassSurface(
        /*withVertexModifier=*/true, /*userKeyword=*/nullptr, MaterialAlphaMode::Blend);
    if (out.shadercMissing)
        GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : out.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(out.success);
    EXPECT_FALSE(out.vsEmpty);
    EXPECT_FALSE(out.fsEmpty);
}

// The grass surface's lit fragment in the compatibility profile. Only this profile resolves the ground color
// under a blade in the fragment (sampleTerrainBaseColor); the full profile reads it from the blade's root.
TEST(ShippedSurfaceCompose, TerrainGrassSurfaceFragmentComposesInTheCompatProfile)
{
    GrassComposeOutcome out;
    {
        const TestSupport::ScopedCompatShaderProfile compat;
        out = ComposeTerrainGrassSurface(/*withVertexModifier=*/false, /*userKeyword=*/nullptr,
                                         MaterialAlphaMode::Blend);
    }
    if (out.shadercMissing)
        GTEST_SKIP() << "shaderc not built into this target";
    for (const auto& e : out.errors)
        ADD_FAILURE() << "Build error: " << e;
    ASSERT_TRUE(out.success);
    EXPECT_FALSE(out.fsEmpty) << "the grass surface produced no fragment SPIR-V";
}

namespace
{
// The stylized water example material (Apps/Editor/Assets/Examples/Materials/Water/WaterFlow_Stylized.material),
// composed from its own directory, where the composer resolves its surface.
MaterialBuildResult ComposeStylizedWaterExample()
{
    const fs::path waterDir = fs::path(EDITOR_WATER_EXAMPLE_DIR);
    MaterialDocument doc{};
    doc.materialName = "Stylized Water - Flow";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "water_stylized.glsl";
    doc.alphaMode = MaterialAlphaMode::Opaque;
    doc.properties["baseColor"] = std::vector<float>{0.2456f, 0.3797f, 0.4528f, 0.85f};
    doc.properties["metallic"] = 0.1f;
    doc.properties["roughness"] = 0.3f;

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    ctx.CacheRoot = MakeTempCacheRoot();
    auto result = BuildMaterialToShaderPackage(
        doc, waterDir / "WaterFlow_Stylized.material", "WaterFlow_Stylized", ctx, ShaderSourceKind::SpirV,
        MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | MaterialKeyword::IBL | MaterialKeyword::Instanced);
    std::error_code ec;
    fs::remove_all(ctx.CacheRoot, ec);
    return result;
}
} // namespace

// The stylized water example takes screen derivatives of its position in its own surface file, which no other gate
// composes. It compiles in both profiles.
TEST(ShippedSurfaceCompose, StylizedWaterExampleComposesInBothProfiles)
{
    ASSERT_TRUE(fs::exists(fs::path(EDITOR_WATER_EXAMPLE_DIR) / "water_stylized.glsl"))
        << "the example surface is not under " << EDITOR_WATER_EXAMPLE_DIR;
    MaterialBuildResult full = ComposeStylizedWaterExample();
    MaterialBuildResult compat;
    {
        const TestSupport::ScopedCompatShaderProfile compatProfile;
        compat = ComposeStylizedWaterExample();
    }
    for (const MaterialBuildResult* result : {&full, &compat})
    {
        for (const auto& e : result->errors)
        {
            if (e.find("shaderc is not available") != std::string::npos)
                GTEST_SKIP() << "shaderc not built into this target";
            ADD_FAILURE() << "Build error: " << e;
        }
        ASSERT_TRUE(result->success);
        ASSERT_NE(result->package, nullptr);
        EXPECT_FALSE(result->package->stageBytes.at("fs").empty());
    }
}

// Compile both grass kernels with the three include roots used by TerrainGrassRenderFeature.
// Pin each workgroup size because the four-way reduction needs a power of four.
static void CheckGrassCompute(const char* name, uint32_t lanes)
{
    const fs::path grassShaders = fs::path(TERRAIN_GRASS_SHADER_SOURCE_DIR);
    ASSERT_TRUE(fs::exists(grassShaders / (std::string(name) + ".comp")))
        << name << " not found under " << grassShaders.string();

    std::vector<std::string> errors;
    const fs::path shaderRoot = MakeTempCacheRoot() / "Shaders";
    ASSERT_TRUE(StageShaderRoot(grassShaders, "TerrainGrass", shaderRoot, errors))
        << (errors.empty() ? std::string("staging failed") : errors.front());

    ShaderProgramCompileRequest req{};
    req.debugName = name;
    req.baseDirectory = shaderRoot / "TerrainGrass";
    req.cacheRoot = MakeTempCacheRoot();
    req.includeDirs = {shaderRoot, fs::path(CBT_SHADER_SOURCE_DIR), shaderRoot / "TerrainGrass"};
    ShaderStageCompileSpec stage{};
    stage.stage = "cs";
    stage.sourcePath = std::string(name) + ".comp";
    stage.entryPoint = "main";
    req.stages.push_back(std::move(stage));

    ShaderProgramCompileResult result{};
    std::string compileError;
    const bool ok = ShaderCompileService::CompileProgramToCache(req, ShaderSourceKind::SpirV, result, &compileError);

    std::error_code ec;
    fs::remove_all(req.cacheRoot, ec);
    fs::remove_all(shaderRoot.parent_path(), ec);

    if (!ok && compileError.find("shaderc is not available") != std::string::npos)
        GTEST_SKIP() << "shaderc not built into this target";
    ASSERT_TRUE(ok) << name << " failed to compile: " << compileError;
    const auto it = result.stageBytes.find("cs");
    ASSERT_NE(it, result.stageBytes.end()) << "no compute stage in the compiled program";
    EXPECT_FALSE(it->second.empty()) << name << " produced no SPIR-V";

    // The four-way sum requires a one-dimensional group with a power of four lanes.
    const auto cs = result.meta.Stages.find("cs");
    ASSERT_NE(cs, result.meta.Stages.end());
    const auto& size = cs->second.ComputeLocalSize;
    ASSERT_TRUE(size.has_value());
    EXPECT_EQ(size->X, lanes);
    EXPECT_EQ(size->Y, 1u);
    EXPECT_EQ(size->Z, 1u);
}

TEST(ShippedSurfaceCompose, TerrainGrassPlacementComputeCompilesThroughRealPipeline)
{
    CheckGrassCompute("terrain_grass_place", 64u);
}

TEST(ShippedSurfaceCompose, TerrainGrassPlanningComputeCompilesThroughRealPipeline)
{
    CheckGrassCompute("terrain_grass_plan", 256u);
}

namespace
{
// The standard surface on a mesh with a second UV, a vertex color and tangents, as the spline
// paving's seam band draws it.
MaterialBuildResult ComposeStandardOnSeamBand(MaterialKeyword materialKeywords)
{
    MaterialDocument doc{};
    doc.materialName = "SeamBandProbe";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/standard_pbr.glsl";

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    ctx.CacheRoot = MakeTempCacheRoot();
    const VertexAttributeFlags band = VertexAttributeFlags::HasPosition | VertexAttributeFlags::HasNormal |
                                      VertexAttributeFlags::HasUV0 | VertexAttributeFlags::HasTangent |
                                      VertexAttributeFlags::HasUV1 | VertexAttributeFlags::HasColor;
    auto result = BuildMaterialToShaderPackage(
        doc, TestPaths::StagedEngineAssetsDir() / "Materials" / "SeamBandProbe.material", "SeamBandProbe", ctx,
        ShaderSourceKind::SpirV,
        MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | MaterialKeyword::IBL | materialKeywords, band);
    std::error_code ec;
    fs::remove_all(ctx.CacheRoot, ec);
    return result;
}

// shaderc runs at optimization level zero, so a GLSL function name survives as an OpName.
bool FragmentNames(const MaterialBuildResult& result, const std::string& needle)
{
    if (result.package == nullptr)
        return false;
    const auto stage = result.package->stageBytes.find("fs");
    if (stage == result.package->stageBytes.end())
        return false;
    return std::search(stage->second.begin(), stage->second.end(), needle.begin(), needle.end()) !=
           stage->second.end();
}

// Whether the fragment module declares OpExecutionMode MaximallyReconvergesKHR (SPV_KHR_maximal_reconvergence).
bool FragmentMaximallyReconverges(const MaterialBuildResult& result)
{
    constexpr uint32_t kExecutionModeMaximallyReconverges = 6023;
    if (result.package == nullptr)
        return false;
    const auto stage = result.package->stageBytes.find("fs");
    if (stage == result.package->stageBytes.end())
        return false;
    const auto words = GameEngine::Rendering::ReadSpirvWords(stage->second);
    if (!words)
        return false;
    return GameEngine::Rendering::SpirvExecutionModeOperands(*words, kExecutionModeMaximallyReconverges).has_value();
}
} // namespace

// The crossfade variant of the standard surface compiles, and only it samples the normal map in the
// frame of uv1.
TEST(ShippedSurfaceCompose, StandardSurfaceCompilesTheUV1CrossfadeOnASeamBand)
{
    const MaterialBuildResult plain = ComposeStandardOnSeamBand(MaterialKeyword::None);
    const MaterialBuildResult crossfade = ComposeStandardOnSeamBand(MaterialKeyword::UV1Crossfade);
    for (const MaterialBuildResult* result : {&plain, &crossfade})
    {
        for (const auto& e : result->errors)
        {
            if (e.find("shaderc is not available") != std::string::npos)
                GTEST_SKIP() << "shaderc not built into this target";
            ADD_FAILURE() << "Build error: " << e;
        }
        ASSERT_TRUE(result->success);
        ASSERT_NE(result->package, nullptr);
    }
    EXPECT_FALSE(FragmentNames(plain, "GE_StandardUV1NormalWS"));
    EXPECT_TRUE(FragmentNames(crossfade, "GE_StandardUV1NormalWS"));
}

// A device with fragment quad operations composes the soft shadow search that a pixel quad shares, any other device
// the per-pixel search. Both forms compile to SPIR-V, the shared form with a maximally reconverging entry, and Metal
// translates the shared form.
TEST(ShippedSurfaceCompose, ShadowedSurfaceCompilesBothBlockerSearchForms)
{
    const bool previousAvailable = AreFragmentQuadOperationsAvailable();
    SetFragmentQuadOperationsAvailable(false);
    const MaterialBuildResult perPixel = ComposeStandardOnSeamBand(MaterialKeyword::None);
    SetFragmentQuadOperationsAvailable(true);
    const MaterialBuildResult quadShared = ComposeStandardOnSeamBand(MaterialKeyword::None);
    SetFragmentQuadOperationsAvailable(previousAvailable);
    for (const MaterialBuildResult* result : {&perPixel, &quadShared})
    {
        for (const auto& e : result->errors)
        {
            if (e.find("shaderc is not available") != std::string::npos)
                GTEST_SKIP() << "shaderc not built into this target";
            ADD_FAILURE() << "Build error: " << e;
        }
        ASSERT_TRUE(result->success);
        ASSERT_NE(result->package, nullptr);
    }
    EXPECT_TRUE(FragmentNames(perPixel, "GE_BlockerSearch"));
    EXPECT_FALSE(FragmentNames(perPixel, "GE_QuadSearchAverageBlocker"));
    EXPECT_TRUE(FragmentNames(quadShared, "GE_QuadSearchAverageBlocker"));
    // The quad's lanes add what they found after the search loop, so only the shared form maximally reconverges.
    EXPECT_FALSE(FragmentMaximallyReconverges(perPixel));
    EXPECT_TRUE(FragmentMaximallyReconverges(quadShared));
#if defined(__APPLE__)
    const auto& fsSpv = quadShared.package->stageBytes.at("fs");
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
    // MetalDeviceCapabilities.FragmentQuadOperationsAreWhatTheCompilerBuilds compiles these two functions.
    EXPECT_NE(translation.Msl.find("quad_shuffle_xor"), std::string::npos);
    EXPECT_NE(translation.Msl.find("simd_ballot"), std::string::npos);
#endif
}

namespace
{
// The triplanar surface in a world pass with `passKeywords`. The Forward+ lit arm of the forward adapter reads the
// render origin from the view parameters; the depth-only arm reads it from the camera block.
MaterialBuildResult ComposeTriplanarSurface(MaterialKeyword passKeywords)
{
    MaterialDocument doc{};
    doc.materialName = "TriplanarProbe";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/triplanar_pbr.glsl";

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    ctx.CacheRoot = MakeTempCacheRoot();
    auto result = BuildMaterialToShaderPackage(
        doc, TestPaths::StagedEngineAssetsDir() / "Materials" / "TriplanarProbe.material", "TriplanarProbe", ctx,
        ShaderSourceKind::SpirV, MaterialKeyword::Instanced | passKeywords);
    std::error_code ec;
    fs::remove_all(ctx.CacheRoot, ec);
    return result;
}
} // namespace

// The triplanar surface adds the pattern coordinate of its pass's sector in both arms of the forward adapter, in
// both profiles.
TEST(ShippedSurfaceCompose, TriplanarSurfaceComposesInBothProfiles)
{
    constexpr MaterialKeyword kLit = MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | MaterialKeyword::IBL;
    std::vector<MaterialBuildResult> results;
    for (const bool compatProfile : {false, true})
    {
        std::optional<TestSupport::ScopedCompatShaderProfile> compat;
        if (compatProfile)
            compat.emplace();
        results.push_back(ComposeTriplanarSurface(kLit));
        results.push_back(ComposeTriplanarSurface(MaterialKeyword::DepthOnlyFragment));
    }
    for (const MaterialBuildResult& result : results)
    {
        for (const auto& e : result.errors)
        {
            if (e.find("shaderc is not available") != std::string::npos)
                GTEST_SKIP() << "shaderc not built into this target";
            ADD_FAILURE() << "Build error: " << e;
        }
        ASSERT_TRUE(result.success);
        ASSERT_NE(result.package, nullptr);
        EXPECT_TRUE(FragmentNames(result, "GE_SectorOriginPatternCoordinate"));
    }
}
