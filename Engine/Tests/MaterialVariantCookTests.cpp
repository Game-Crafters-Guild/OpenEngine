// The cooked-material contract: a project's material variants are compiled
// ahead of time into a shader cache, that cache travels with the content, and a
// runtime with NO shader compiler resolves every cooked variant from it.
//
// Both halves are proven against the real material path (ShaderComposer ->
// ShaderCompileService), not a stand-in:
//  - RELOCATION: cook under directory A, move the whole tree to B, resolve from
//    B. Anything machine-specific in the composed source or the cache key shows
//    up here as a miss.
//  - COOK-ONLY: with ShaderCompileService::SetCompilerAvailable(false) the
//    process behaves exactly as a shaderc-less build (wasm). A cooked variant
//    must still yield SPIR-V; an uncooked one must fail with a message naming
//    the entry that was missing.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "AssetCore/GUID.h"
#include "Components/Rendering/ParticleRenderer.h"
#include "GPUFogParticles/GPUFogParticlesMaterial.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetDocument.h"
#include "Particles/Rendering/ParticleMaterials.h"
#include "EZTreeECS/EZTreeRuntimeMaterials.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "Engine/Rendering/PackageShaderDirs.h"
#include "TerrainGrass/GrassDrawMode.h"
#include "TerrainGrass/GrassMaterialKeywords.h"
#include "Engine/Rendering/ShaderGraphMaterial.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/ViewParamsLayout.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/ShaderCache/ShaderProgramIndex.h"
#include "Source/Materials/Shader/SpirvInstructions.h"
#include "Types/FlatMap.h"
#include "Types/PathUtils.h"

#include "EngineLogCapture.h"
#include "ScopedCompatShaderProfile.h"
#include "StagedTestPaths.h"
#include "TestEnvVar.h"
#include "WebWgslCook.h"

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{
namespace fs = std::filesystem;

struct TempTree
{
    fs::path Root;

    explicit TempTree(const char* prefix)
    {
        static std::atomic<uint32_t> counter{0};
        Root = fs::temp_directory_path()
             / (std::string(prefix) + "_"
                + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "_"
                + std::to_string(counter.fetch_add(1)));
        fs::create_directories(Root);
    }
    ~TempTree()
    {
        std::error_code ec;
        fs::remove_all(Root, ec);
    }
};

void WriteTextFile(const fs::path& p, const std::string& text)
{
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f << text;
}

// Minimal conforming surface: the adapter calls exactly this signature.
constexpr const char* kProbeSurface =
    "SurfaceOutput EvaluateSurface(SurfaceInput sIn)\n"
    "{\n"
    "    SurfaceOutput o = DefaultSurfaceOutput();\n"
    "    o.baseColor = vec3(0.25, 0.5, 0.75);\n"
    "    o.normalWS = normalize(sIn.normalWS);\n"
    "    return o;\n"
    "}\n";

// Restores the compiler on every exit, including a failed assertion.
struct ScopedCookOnlyRuntime
{
    ScopedCookOnlyRuntime() { ShaderCompileService::SetCompilerAvailable(false); }
    ~ScopedCookOnlyRuntime() { ShaderCompileService::SetCompilerAvailable(true); }
};

using TestSupport::ScopedCompatShaderProfile;

// The SPIR-V target feeds the program cache KEY, and a device publishes its own at init —
// so in a suite where anything created a device first, every later compile keys at that
// backend's target. A cache cooked for the web was keyed at the default 1.5, so a test
// asserting the runtime addresses that cache has to pin the target as deliberately as it
// pins the compat profile, or it passes alone and fails after any device-creating test.
struct ScopedWebCacheSpirvTarget
{
    using Target = Rendering::ShaderCompileService::SpirvTarget;
    ScopedWebCacheSpirvTarget() : Prev(Rendering::ShaderCompileService::MaxSupportedSpirv())
    {
        Rendering::ShaderCompileService::SetMaxSupportedSpirv(Target::Spirv_1_5);
    }
    ~ScopedWebCacheSpirvTarget() { Rendering::ShaderCompileService::SetMaxSupportedSpirv(Prev); }
    Target Prev;
};

// A project laid out the way the export step ships one: material + surface
// shader under Shaders/, and the cooked cache beside them.
struct CookedProject
{
    fs::path Root;
    fs::path MaterialPath;
    MaterialBuildContext Context;
};

CookedProject MakeProject(const fs::path& root, const fs::path& engineShaderDir)
{
    CookedProject p{};
    p.Root = root;
    p.MaterialPath = root / "Materials" / "probe.material";
    fs::create_directories(p.MaterialPath.parent_path());
    WriteTextFile(root / "Shaders" / "Surfaces" / "probe_surface.glsl", kProbeSurface);

    p.Context.AdapterShaderDir = engineShaderDir;
    p.Context.PackageShaderDirs = {root / "Shaders"};
    p.Context.ProjectRoots = {root};
    p.Context.CacheRoot = root / ".Cache" / "Shaders";
    return p;
}

MaterialDocument MakeDocument()
{
    MaterialDocument doc{};
    doc.materialName = "CookProbe";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/probe_surface.glsl";
    return doc;
}

// The pass-keyword sets a forward-rendered opaque material is asked for: the
// colour pass and the depth/shadow pass. Anything the cook does not enumerate
// is a miss at runtime, loudly, by name.
constexpr MaterialKeyword kColorVariant =
    MaterialKeyword::Instanced | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows;
constexpr MaterialKeyword kDepthVariant = MaterialKeyword::Instanced;

// One depth-variant build of a project at `root` whose surface is generated under its cache root and
// referenced by its absolute UTF-8 path, as a graph material writes it.
MaterialBuildResult BuildWithASurfaceUnderTheCacheRoot(const fs::path& root, const fs::path& engineShaderDir)
{
    const CookedProject project = MakeProject(root, engineShaderDir);
    const fs::path surface = project.Context.CacheRoot / "Generated" / "probe_surface.glsl";
    WriteTextFile(surface, kProbeSurface);
    MaterialDocument doc = MakeDocument();
    doc.surfaceShader = PathToUtf8(surface);
    return BuildMaterialToShaderPackage(doc, project.MaterialPath, "cook_probe", project.Context,
                                        ShaderSourceKind::SpirV, kDepthVariant, VertexAttributeFlags::StandardMesh);
}

} // namespace

class MaterialVariantCook : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_EngineShaderDir =
            GameEngine::TestPaths::StagedRoot() / "Engine" / "Modules" / "Rendering" / "Shaders";
        if (!fs::exists(m_EngineShaderDir))
            GTEST_SKIP() << "Staged engine shader tree not found: " << PathToUtf8(m_EngineShaderDir);

        // The cook itself needs a compiler; without one there is nothing to
        // prove about serving its output.
        if (!ShaderCompileService::IsCompilerAvailable())
            GTEST_SKIP() << "no shader compiler in this build";
    }

    // One variant through the real material build path.
    MaterialBuildResult Build(const CookedProject& project, MaterialKeyword passKeywords,
                              VertexAttributeFlags vertexFlags = VertexAttributeFlags::StandardMesh)
    {
        return BuildMaterialToShaderPackage(MakeDocument(), project.MaterialPath, "cook_probe",
                                            project.Context, ShaderSourceKind::SpirV, passKeywords, vertexFlags);
    }

    fs::path m_EngineShaderDir;
};

TEST_F(MaterialVariantCook, CookedVariantsRelocateAndResolveWithoutACompiler)
{
    TempTree cookDir("ge_variant_cook_a");
    TempTree shipDir("ge_variant_cook_b");

    // --- Cook, in directory A.
    const CookedProject cooked = MakeProject(cookDir.Root, m_EngineShaderDir);
    for (const MaterialKeyword variant : {kColorVariant, kDepthVariant})
    {
        const MaterialBuildResult built = Build(cooked, variant);
        ASSERT_TRUE(built.success) << "cook failed for keywords "
                                   << static_cast<uint64_t>(variant) << ": "
                                   << (built.errors.empty() ? std::string{} : built.errors.front());
        ASSERT_NE(built.package, nullptr);
        EXPECT_FALSE(built.package->stageBytes.empty());
    }

    // --- Ship: the whole tree moves, cache included.
    std::error_code ec;
    fs::copy(cookDir.Root, shipDir.Root,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    ASSERT_FALSE(ec) << ec.message();
    fs::remove_all(cookDir.Root, ec);

    // --- Run, in directory B, as a runtime with no compiler.
    const CookedProject shipped = MakeProject(shipDir.Root, m_EngineShaderDir);
    const uint64_t compilesBefore = ShaderCompileService::GetTotalCompilations();
    {
        ScopedCookOnlyRuntime cookOnly;
        ASSERT_FALSE(ShaderCompileService::IsCompilerAvailable());

        for (const MaterialKeyword variant : {kColorVariant, kDepthVariant})
        {
            const MaterialBuildResult served = Build(shipped, variant);
            ASSERT_TRUE(served.success)
                << "cooked variant " << static_cast<uint64_t>(variant)
                << " did not survive relocation: "
                << (served.errors.empty() ? std::string{} : served.errors.front());
            ASSERT_NE(served.package, nullptr);
            EXPECT_FALSE(served.package->stageBytes.empty())
                << "a served variant must carry the SPIR-V the pipeline is built from";
            EXPECT_GT(served.package->stageBytes.count("vs"), 0u);
            EXPECT_GT(served.package->stageBytes.count("fs"), 0u);
        }
    }
    EXPECT_EQ(ShaderCompileService::GetTotalCompilations(), compilesBefore)
        << "every variant must have been SERVED from the cooked cache, not recompiled";
}

TEST_F(MaterialVariantCook, UncookedVariantFailsWithAnActionableMessage)
{
    TempTree cookDir("ge_variant_cook_gap");
    const CookedProject project = MakeProject(cookDir.Root, m_EngineShaderDir);

    ASSERT_TRUE(Build(project, kColorVariant).success);

    ScopedCookOnlyRuntime cookOnly;
    // A keyword combination the cook never enumerated.
    const MaterialBuildResult missed =
        Build(project, kColorVariant | MaterialKeyword::AlphaTest);
    EXPECT_FALSE(missed.success);
    ASSERT_FALSE(missed.errors.empty());

    std::string joined;
    for (const std::string& e : missed.errors)
        joined += e + "\n";
    EXPECT_NE(joined.find("program.shaderpkg"), std::string::npos)
        << "the miss must name the cache entry it expected:\n" << joined;
    EXPECT_NE(joined.find("Cook"), std::string::npos)
        << "the miss must say how to produce it:\n" << joined;
}

// --- Program index ----------------------------------------------------------
//
// The cook records each variant's build inputs against the program it built; a
// runtime that ships the cache loads a variant's program through that index
// without composing its source or hashing its include closure.

namespace
{
std::string FirstError(const MaterialBuildResult& build)
{
    return build.errors.empty() ? std::string{} : build.errors.front();
}

// The index entries of cooked variants: each build's input key and its package
// under the cache root, as the cook records them.
std::vector<ShaderProgramIndex::Entry> IndexEntries(const std::vector<MaterialBuildResult>& builds,
                                                    const fs::path& cacheRoot)
{
    std::vector<ShaderProgramIndex::Entry> entries;
    for (const MaterialBuildResult& build : builds)
        entries.push_back({build.programIndexKey,
                           PathToUtf8(build.generatedShaderPkgPath.lexically_relative(cacheRoot)),
                           build.programIndexDeviceInputs});
    return entries;
}

// The files the cooked builds read, which the index records as its sources.
std::vector<fs::path> IndexSources(const std::vector<MaterialBuildResult>& builds)
{
    std::vector<fs::path> sources;
    for (const MaterialBuildResult& build : builds)
        sources.insert(sources.end(), build.includeClosurePaths.begin(), build.includeClosurePaths.end());
    return sources;
}

// Writes the index of `builds` into `project`'s cache root, as the cook does.
bool WriteProgramIndex(const CookedProject& project, const std::vector<MaterialBuildResult>& builds,
                       std::string& error)
{
    return ShaderProgramIndex::Write(project.Context.CacheRoot / kShaderProgramIndexFileName,
                                     IndexEntries(builds, project.Context.CacheRoot), IndexSources(builds),
                                     project.Context, &error);
}

// `cooked`'s tree copied to `shipDir` as a shipped runtime sees it: its cache read-only with the
// index beside the programs, and a writable cache of its own.
CookedProject ShipCookedProject(const CookedProject& cooked, const fs::path& shipDir, const fs::path& engineShaderDir)
{
    std::error_code ec;
    fs::copy(cooked.Root, shipDir, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    CookedProject shipped = MakeProject(shipDir, engineShaderDir);
    shipped.Context.AssetSourceRoots = {{"project", shipped.Root}};
    shipped.Context.ReadOnlyCacheRoots = {shipped.Root / ".Cache" / "Shaders"};
    shipped.Context.CacheRoot = shipDir / "UserCache";
    return shipped;
}

std::shared_ptr<const ShaderProgramIndex> LoadShippedIndex(const CookedProject& shipped, std::string& reason)
{
    return ShaderProgramIndex::Load(shipped.Root / ".Cache" / "Shaders" / kShaderProgramIndexFileName,
                                    shipped.Context, &reason);
}
} // namespace

TEST_F(MaterialVariantCook, ProgramIndexFindsEachCookedVariantAndRefusesAStaleIndex)
{
    TempTree cookDir("ge_program_index");
    CookedProject project = MakeProject(cookDir.Root, m_EngineShaderDir);
    project.Context.AssetSourceRoots = {{"project", project.Root}};
    std::vector<MaterialBuildResult> builds;
    for (const MaterialKeyword variant : {kColorVariant, kDepthVariant})
    {
        builds.push_back(Build(project, variant));
        ASSERT_TRUE(builds.back().success) << FirstError(builds.back());
    }
    ASSERT_NE(builds[0].programIndexKey, builds[1].programIndexKey);

    const fs::path indexPath = project.Context.CacheRoot / kShaderProgramIndexFileName;
    std::string error;
    ASSERT_TRUE(WriteProgramIndex(project, builds, error)) << error;
    std::string reason;
    const std::shared_ptr<const ShaderProgramIndex> index = ShaderProgramIndex::Load(indexPath, project.Context, &reason);
    ASSERT_NE(index, nullptr) << reason;
    for (const MaterialBuildResult& build : builds)
        EXPECT_EQ(index->Find(build.programIndexKey).lexically_normal(),
                  build.generatedShaderPkgPath.lexically_normal());
    EXPECT_TRUE(index->Find(builds[0].programIndexKey ^ 1u).empty());

    // Keys made for another SPIR-V target name other programs: that index is not used.
    {
        using Target = ShaderCompileService::SpirvTarget;
        const Target cooked = ShaderCompileService::MaxSupportedSpirv();
        ShaderCompileService::SetMaxSupportedSpirv(cooked == Target::Spirv_1_6 ? Target::Spirv_1_5 : Target::Spirv_1_6);
        const std::shared_ptr<const ShaderProgramIndex> otherTarget =
            ShaderProgramIndex::Load(indexPath, project.Context, &reason);
        ShaderCompileService::SetMaxSupportedSpirv(cooked);
        EXPECT_EQ(otherTarget, nullptr);
        EXPECT_NE(reason.find("cooked for"), std::string::npos) << reason;
    }

    // An index written under another version is not read.
    {
        std::fstream file(indexPath, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(8);
        const uint32_t otherVersion = kShaderProgramIndexVersion + 1;
        file.write(reinterpret_cast<const char*>(&otherVersion), sizeof(otherVersion));
    }
    EXPECT_EQ(ShaderProgramIndex::Load(indexPath, project.Context, &reason), nullptr);
    EXPECT_NE(reason.find("version"), std::string::npos) << reason;
}

// A surface generated under a cache root in a folder named "Café" keys the program index by its path
// under that root, so a project that moves keeps the key. The code page spells this name, but the
// reference is UTF-8 text. This test is red only on a machine whose code page is not UTF-8.
TEST_F(MaterialVariantCook, ASurfaceUnderACacheRootInAFolderTheCodePageSpellsKeysByItsPathUnderTheRoot)
{
    TempTree first("ge_variant_cook_cafe_a");
    TempTree second("ge_variant_cook_cafe_b");
    const fs::path folder = PathFromUtf8("Caf\xC3\xA9");
    const MaterialBuildResult atFirst = BuildWithASurfaceUnderTheCacheRoot(first.Root / folder, m_EngineShaderDir);
    const MaterialBuildResult atSecond = BuildWithASurfaceUnderTheCacheRoot(second.Root / folder, m_EngineShaderDir);
    ASSERT_TRUE(atFirst.success) << FirstError(atFirst);
    ASSERT_TRUE(atSecond.success) << FirstError(atSecond);
    EXPECT_EQ(atSecond.programIndexKey, atFirst.programIndexKey);
}

// A surface that a material names below its own folder, in a folder named "Café", is included by the
// authored text, also when a deeper include root holds the file. The code page spells this name, but
// the reference is UTF-8 text. This test is red only on a machine whose code page is not UTF-8.
TEST_F(MaterialVariantCook, ASurfaceInAFolderTheCodePageSpellsIsIncludedByItsAuthoredText)
{
    TempTree tree("ge_variant_cook_cafe_include");
    CookedProject project = MakeProject(tree.Root, m_EngineShaderDir);
    const fs::path materialDir = project.MaterialPath.parent_path();
    const std::string reference = "Caf\xC3\xA9/probe_surface.glsl";
    WriteTextFile(materialDir / PathFromUtf8(reference), kProbeSurface);
    project.Context.PackageShaderDirs.push_back(materialDir / PathFromUtf8("Caf\xC3\xA9"));
    MaterialDocument doc = MakeDocument();
    doc.surfaceShader = reference;
    ShaderVariantKey key{};
    key.vertexFlags = VertexAttributeFlags::StandardMesh;
    key.materialKeywords = kDepthVariant;

    std::vector<std::string> errors;
    const ComposedShaderSource composed = ShaderComposer::Compose(doc, key, materialDir, project.Context, &errors);
    ASSERT_TRUE(errors.empty()) << errors.front();
    EXPECT_NE(composed.fragmentSource.find("#include \"" + reference + "\""), std::string::npos)
        << composed.fragmentSource.substr(0, 4096);
}

TEST_F(MaterialVariantCook, IndexedVariantResolvesWithoutComposing)
{
    TempTree cookDir("ge_program_index_cook");
    TempTree shipDir("ge_program_index_ship");

    CookedProject cooked = MakeProject(cookDir.Root, m_EngineShaderDir);
    cooked.Context.AssetSourceRoots = {{"project", cooked.Root}};
    std::vector<MaterialBuildResult> builds;
    builds.push_back(Build(cooked, kColorVariant));
    ASSERT_TRUE(builds[0].success) << FirstError(builds[0]);
    std::string error;
    ASSERT_TRUE(WriteProgramIndex(cooked, builds, error)) << error;

    // The shipped runtime: its cache read-only with the index, no compiler.
    std::string reason;
    CookedProject shipped = ShipCookedProject(cooked, shipDir.Root, m_EngineShaderDir);
    shipped.Context.ProgramIndex = LoadShippedIndex(shipped, reason);
    ASSERT_NE(shipped.Context.ProgramIndex, nullptr) << reason;
    // And no adapter templates once the index is loaded, so any composition fails.
    shipped.Context.AdapterShaderDir = shipDir.Root / "NoAdapters";
    fs::create_directories(shipped.Context.AdapterShaderDir);

    ScopedCookOnlyRuntime cookOnly;
    const MaterialBuildResult served = Build(shipped, kColorVariant);
    ASSERT_TRUE(served.success) << FirstError(served);
    ASSERT_NE(served.package, nullptr);
    EXPECT_EQ(served.package->stageBytes, builds[0].package->stageBytes)
        << "the index must serve the program the cook built for these inputs";
    EXPECT_TRUE(served.composedVertexSource.empty() && served.composedFragmentSource.empty())
        << "an indexed variant composes nothing";
    EXPECT_EQ(shipped.Context.ProgramIndex->GetCounts().Hits, 1u);
}

namespace
{
// Every device shader input: the device a desktop cook serves.
constexpr DeviceShaderInputMask kDesktopDeviceInputs =
    kInterpolationFunctionsInput | kClipDistancesInput | kFragmentQuadOperationsInput;

// A desktop device's compile inputs for the scope: the full profile, with the device shader inputs in `inputs` and
// without the others. Restores the previous inputs on every exit, including a failed assertion.
struct ScopedDesktopDevice
{
    explicit ScopedDesktopDevice(DeviceShaderInputMask inputs)
    {
        SetCompatShaderProfile(false);
        SetInterpolationFunctionsAvailable((inputs & kInterpolationFunctionsInput) != 0);
        SetClipDistancesAvailable((inputs & kClipDistancesInput) != 0);
        SetFragmentQuadOperationsAvailable((inputs & kFragmentQuadOperationsInput) != 0);
    }
    ~ScopedDesktopDevice()
    {
        SetCompatShaderProfile(PreviousCompat);
        SetInterpolationFunctionsAvailable(PreviousInterpolationFunctions);
        SetClipDistancesAvailable(PreviousClipDistances);
        SetFragmentQuadOperationsAvailable(PreviousFragmentQuadOperations);
    }
    ScopedDesktopDevice(const ScopedDesktopDevice&) = delete;
    ScopedDesktopDevice& operator=(const ScopedDesktopDevice&) = delete;
    const bool PreviousCompat = IsCompatShaderProfile();
    const bool PreviousInterpolationFunctions = AreInterpolationFunctionsAvailable();
    const bool PreviousClipDistances = AreClipDistancesAvailable();
    const bool PreviousFragmentQuadOperations = AreFragmentQuadOperationsAvailable();
};

bool TakesFragmentQuadOperations(const MaterialBuildResult& build)
{
    for (const std::string& define : build.composedDefines)
        if (define == kFragmentQuadOperationsDefine)
            return true;
    return false;
}
} // namespace

// A desktop cook keys its programs on a device with fragment quad operations, and a desktop Vulkan device without
// maximal reconvergence resolves them off. Only the programs that shade with shadows take
// GE_FRAGMENT_QUAD_OPERATIONS: every other program is the same on that device, and the index serves it without composing.
TEST_F(MaterialVariantCook, ADeviceWithoutFragmentQuadOperationsIsServedTheProgramsThatDoNotTakeTheDefine)
{
    TempTree cookDir("ge_program_index_quad_cook");
    TempTree shipDir("ge_program_index_quad_ship");

    CookedProject cooked = MakeProject(cookDir.Root, m_EngineShaderDir);
    cooked.Context.AssetSourceRoots = {{"project", cooked.Root}};
    std::vector<MaterialBuildResult> builds;
    {
        const ScopedDesktopDevice cookedDevice(kDesktopDeviceInputs);
        for (const MaterialKeyword variant : {kColorVariant, kDepthVariant})
        {
            builds.push_back(Build(cooked, variant));
            ASSERT_TRUE(builds.back().success) << FirstError(builds.back());
        }
        std::string error;
        ASSERT_TRUE(WriteProgramIndex(cooked, builds, error)) << error;
    }
    ASSERT_TRUE(TakesFragmentQuadOperations(builds[0])) << "the colour pass shades with shadows";
    ASSERT_FALSE(TakesFragmentQuadOperations(builds[1])) << "the depth pass shades nothing";

    // The shipped runtime on a device without fragment quad operations: its cache read-only with the index, no
    // compiler and no adapter templates, so a variant the index does not serve cannot compose.
    const ScopedDesktopDevice runtimeDevice(
        static_cast<DeviceShaderInputMask>(kDesktopDeviceInputs & ~kFragmentQuadOperationsInput));
    std::string reason;
    CookedProject shipped = ShipCookedProject(cooked, shipDir.Root, m_EngineShaderDir);
    shipped.Context.ProgramIndex = LoadShippedIndex(shipped, reason);
    ASSERT_NE(shipped.Context.ProgramIndex, nullptr) << reason;
    shipped.Context.AdapterShaderDir = shipDir.Root / "NoAdapters";
    fs::create_directories(shipped.Context.AdapterShaderDir);

    ScopedCookOnlyRuntime cookOnly;
    const MaterialBuildResult served = Build(shipped, kDepthVariant);
    ASSERT_TRUE(served.success) << FirstError(served);
    ASSERT_NE(served.package, nullptr);
    EXPECT_EQ(served.package->stageBytes, builds[1].package->stageBytes)
        << "the index must serve the program the cook built for the depth pass";
    EXPECT_TRUE(served.composedVertexSource.empty() && served.composedFragmentSource.empty())
        << "an indexed variant composes nothing";
    EXPECT_EQ(shipped.Context.ProgramIndex->GetCounts().Hits, 1u);

    // This device composes the colour pass without the define, so the program cooked with it must not serve it. With
    // no compiler and no adapter templates, the variant cannot build here.
    const MaterialBuildResult colour = Build(shipped, kColorVariant);
    EXPECT_FALSE(colour.success) << "a device without fragment quad operations was served a program that uses them";
    EXPECT_EQ(shipped.Context.ProgramIndex->GetCounts().Hits, 1u);
    EXPECT_EQ(shipped.Context.ProgramIndex->GetCounts().Misses, 1u);
    // The start-up line: one of the two cooked variants serves this device, and the line names the input.
    EXPECT_EQ(shipped.Context.ProgramIndex->ServedOnThisDevice(), 1u);
    EXPECT_EQ(shipped.Context.ProgramIndex->DeviceInputsDifference(),
              "the cook's device had fragment quad operations and this one does not");
}

// Each device shader input reaches only the programs that read it. A device without one input that the cook's device
// had keeps the index, and is served every entry that does not read that input.
TEST_F(MaterialVariantCook, ADeviceWithoutOneDeviceShaderInputKeepsTheEntriesThatDoNotReadIt)
{
    TempTree cacheDir("ge_program_index_device_inputs");
    MaterialBuildContext context;
    context.CacheRoot = cacheDir.Root;
    const fs::path indexPath = cacheDir.Root / kShaderProgramIndexFileName;
    for (const DeviceShaderInput& input : kDeviceShaderInputs)
    {
        SCOPED_TRACE(std::string(input.Capability));
        {
            const ScopedDesktopDevice cookedDevice(kDesktopDeviceInputs);
            std::string error;
            ASSERT_TRUE(ShaderProgramIndex::Write(
                indexPath, {{1, "reads/program.shaderpkg", input.Bit}, {2, "other/program.shaderpkg", 0}}, {}, context,
                &error))
                << error;
        }
        const ScopedDesktopDevice runtimeDevice(static_cast<DeviceShaderInputMask>(kDesktopDeviceInputs & ~input.Bit));
        std::string reason;
        const std::shared_ptr<const ShaderProgramIndex> index = ShaderProgramIndex::Load(indexPath, context, &reason);
        ASSERT_NE(index, nullptr) << "a device without one device shader input refused the whole index: " << reason;
        EXPECT_EQ(index->ServedOnThisDevice(), 1u);
        EXPECT_EQ(index->DeviceInputsDifference(),
                  "the cook's device had " + std::string(input.Capability) + " and this one does not");
    }
}

// An entry that reads two inputs serves only a device that matches the cook's device in both, in either direction:
// the terrain's program reads the clip distances, which match, and the fragment quad operations, which do not.
TEST_F(MaterialVariantCook, AnEntryServesOnlyADeviceThatMatchesTheCookInEveryInputItReads)
{
    TempTree cacheDir("ge_program_index_every_input");
    MaterialBuildContext context;
    context.CacheRoot = cacheDir.Root;
    const fs::path indexPath = cacheDir.Root / kShaderProgramIndexFileName;
    constexpr auto kTerrain = static_cast<DeviceShaderInputMask>(kClipDistancesInput | kFragmentQuadOperationsInput);
    constexpr auto kNoQuad = static_cast<DeviceShaderInputMask>(kDesktopDeviceInputs & ~kFragmentQuadOperationsInput);
    for (const auto& [cooked, device] : {std::pair{kDesktopDeviceInputs, kNoQuad}, std::pair{kNoQuad, kDesktopDeviceInputs}})
    {
        {
            const ScopedDesktopDevice cookedDevice(cooked);
            std::string error;
            ASSERT_TRUE(ShaderProgramIndex::Write(
                indexPath, {{1, "both/program.shaderpkg", kTerrain}, {2, "other/program.shaderpkg", 0}}, {}, context,
                &error))
                << error;
        }
        const ScopedDesktopDevice runtimeDevice(device);
        std::string reason;
        const std::shared_ptr<const ShaderProgramIndex> index = ShaderProgramIndex::Load(indexPath, context, &reason);
        ASSERT_NE(index, nullptr) << reason;
        EXPECT_EQ(index->ServedOnThisDevice(), 1u) << index->DeviceInputsDifference();
    }
}

// A bit that is no device shader input, in the cook's device inputs or in an entry's, makes the index corrupt.
TEST_F(MaterialVariantCook, AProgramIndexThatRecordsAnUnknownDeviceShaderInputIsRefusedAsCorrupt)
{
    TempTree cacheDir("ge_program_index_unknown_input");
    MaterialBuildContext context;
    context.CacheRoot = cacheDir.Root;
    const fs::path indexPath = cacheDir.Root / kShaderProgramIndexFileName;
    const ScopedDesktopDevice device(kDesktopDeviceInputs);
    constexpr DeviceShaderInputMask kUnknownInput = 1u << 3;
    const std::vector<ShaderProgramIndex::Entry> entries = {{1, "reads/program.shaderpkg", kFragmentQuadOperationsInput}};
    std::string error;
    std::string reason;

    // The cook's device inputs follow the magic (8 bytes), the version (4) and the compile inputs' length (4) and text.
    ASSERT_TRUE(ShaderProgramIndex::Write(indexPath, entries, {}, context, &error)) << error;
    {
        std::fstream file(indexPath, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(static_cast<std::streamoff>(16 + ShaderProgramIndex::CurrentCompileInputs().size()));
        file.put(static_cast<char>(kUnknownInput));
    }
    EXPECT_EQ(ShaderProgramIndex::Load(indexPath, context, &reason), nullptr);
    EXPECT_EQ(reason, PathToUtf8(indexPath) +
                          " is corrupt: it records the cook's device with an unknown device shader input"
                          "; cook the materials again");

    // The one entry's device inputs are the file's last byte.
    ASSERT_TRUE(ShaderProgramIndex::Write(indexPath, entries, {}, context, &error)) << error;
    {
        std::fstream file(indexPath, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(-1, std::ios::end);
        file.put(static_cast<char>(kFragmentQuadOperationsInput | kUnknownInput));
    }
    EXPECT_EQ(ShaderProgramIndex::Load(indexPath, context, &reason), nullptr);
    EXPECT_EQ(reason, PathToUtf8(indexPath) +
                          " is corrupt: an entry reads an unknown device shader input; cook the materials again");
}

// A shader source edited after the cook (a patch, a mod, a fix made in the shipped tree) changes
// the program a variant composes to while leaving every input the index keys on alone. The index
// records the sources its programs were composed from and is refused when one changed, so the
// variant composes from the edited source instead of loading the program cooked from the old one.
TEST_F(MaterialVariantCook, ProgramIndexIsRefusedWhenAShippedSourceChanged)
{
    TempTree cookDir("ge_program_index_stale_cook");
    TempTree shipDir("ge_program_index_stale_ship");
    CookedProject cooked = MakeProject(cookDir.Root, m_EngineShaderDir);
    cooked.Context.AssetSourceRoots = {{"project", cooked.Root}};
    std::vector<MaterialBuildResult> builds;
    builds.push_back(Build(cooked, kColorVariant));
    ASSERT_TRUE(builds[0].success) << FirstError(builds[0]);
    std::string error;
    ASSERT_TRUE(WriteProgramIndex(cooked, builds, error)) << error;

    std::string reason;
    CookedProject shipped = ShipCookedProject(cooked, shipDir.Root, m_EngineShaderDir);
    ASSERT_NE(LoadShippedIndex(shipped, reason), nullptr) << "the unedited shipped tree must keep its index: " << reason;
    std::string surface = kProbeSurface;
    surface.replace(surface.find("vec3(0.25, 0.5, 0.75)"), 21, "vec3(0.75, 0.5, 0.25)");
    WriteTextFile(shipped.Root / "Shaders" / "Surfaces" / "probe_surface.glsl", surface);

    shipped.Context.ProgramIndex = LoadShippedIndex(shipped, reason);
    EXPECT_EQ(shipped.Context.ProgramIndex, nullptr) << "an index whose sources changed was trusted";
    EXPECT_NE(reason.find("Surfaces/probe_surface.glsl"), std::string::npos) << reason;
    const MaterialBuildResult rebuilt = Build(shipped, kColorVariant);
    ASSERT_TRUE(rebuilt.success) << FirstError(rebuilt);
    EXPECT_NE(rebuilt.package->stageBytes, builds[0].package->stageBytes)
        << "the variant must come from the edited source, not the program cooked from the old one";
}

// A variant the index names but whose package cannot be served composes and hashes like any other
// miss, and counts as one: the served count is what loaded without composing.
TEST_F(MaterialVariantCook, AnIndexedVariantWhosePackageIsGoneCountsAsAMiss)
{
    TempTree cookDir("ge_program_index_gone_cook");
    TempTree shipDir("ge_program_index_gone_ship");
    CookedProject cooked = MakeProject(cookDir.Root, m_EngineShaderDir);
    cooked.Context.AssetSourceRoots = {{"project", cooked.Root}};
    std::vector<MaterialBuildResult> builds;
    builds.push_back(Build(cooked, kColorVariant));
    ASSERT_TRUE(builds[0].success) << FirstError(builds[0]);
    std::string error;
    ASSERT_TRUE(WriteProgramIndex(cooked, builds, error)) << error;

    std::string reason;
    CookedProject shipped = ShipCookedProject(cooked, shipDir.Root, m_EngineShaderDir);
    shipped.Context.ProgramIndex = LoadShippedIndex(shipped, reason);
    ASSERT_NE(shipped.Context.ProgramIndex, nullptr) << reason;
    const fs::path package = shipped.Context.ProgramIndex->Find(builds[0].programIndexKey);
    ASSERT_FALSE(package.empty());
    std::error_code ec;
    fs::remove(package, ec);

    const MaterialBuildResult served = Build(shipped, kColorVariant);
    ASSERT_TRUE(served.success) << FirstError(served);
    EXPECT_FALSE(served.composedVertexSource.empty()) << "a variant whose package is gone composes";
    EXPECT_EQ(shipped.Context.ProgramIndex->GetCounts().Hits, 0u) << "a composed variant was counted as served";
    EXPECT_EQ(shipped.Context.ProgramIndex->GetCounts().Misses, 1u);
}

// A variant the export did not ship is named with its pass and the fix once, at its first miss; a repeat of the
// same variant adds no such line.
TEST_F(MaterialVariantCook, AVariantTheExportDidNotShipIsNamedOnceWithTheFix)
{
    TempTree cookDir("ge_program_index_unshipped_cook");
    TempTree shipDir("ge_program_index_unshipped_ship");
    CookedProject cooked = MakeProject(cookDir.Root, m_EngineShaderDir);
    cooked.Context.AssetSourceRoots = {{"project", cooked.Root}};
    std::vector<MaterialBuildResult> builds;
    builds.push_back(Build(cooked, kColorVariant));
    ASSERT_TRUE(builds[0].success) << FirstError(builds[0]);
    std::string error;
    ASSERT_TRUE(WriteProgramIndex(cooked, builds, error)) << error;
    std::string reason;
    CookedProject shipped = ShipCookedProject(cooked, shipDir.Root, m_EngineShaderDir);
    shipped.Context.ProgramIndex = LoadShippedIndex(shipped, reason);
    ASSERT_NE(shipped.Context.ProgramIndex, nullptr) << reason;

    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
        for (int repeat = 0; repeat < 3; ++repeat)
            ASSERT_TRUE(Build(shipped, kDepthVariant).success);
        ASSERT_TRUE(Build(shipped, kColorVariant).success);
    }
    const auto named = std::ranges::count_if(lines, [](const std::string& line) {
        return line.find("the export did not ship this program") != std::string::npos;
    });
    ASSERT_EQ(named, 1) << "lines: " << lines.size();
    const std::string& line = *std::ranges::find_if(lines, [](const std::string& line) {
        return line.find("the export did not ship this program") != std::string::npos;
    });
    EXPECT_NE(line.find("'cook_probe' (pass keywords GE_INSTANCED)"), std::string::npos) << line;
    EXPECT_NE(line.find("name the effect's component in a shipped scene, prefab or script"), std::string::npos) << line;
}

// --- Web profile -----------------------------------------------------------
//
// A browser ingests no SPIR-V, so a cooked variant that only carries SPIR-V is
// unusable there. The desktop material SPIR-V is not translatable either: the
// GE_INSTANCED path fetches instances through buffer_device_address
// (PhysicalStorageBufferAddresses, which naga refuses outright) and the
// fragment stage indexes bindless arrays non-uniformly. The compat profile
// replaces both — plain SSBO + push constant, fixed material bindings — and
// this test is the proof that what it produces survives the whole browser
// toolchain: glslc --target-env=vulkan1.1 -> spirv-opt split -> naga -> tint.

namespace
{

constexpr std::string_view kShaderCookPrefix = "shadercook: ";
constexpr std::string_view kAbsentProgram = " not found";

// shadercook.py reports a toolchain program that is absent as "shadercook: <program> not found"
// and names the fix. The interpreter's own text (the Windows Store alias says "Python was not
// found") does not match.
bool ReportsAnAbsentToolchainProgram(const std::string& output)
{
    const size_t prefix = output.find(kShaderCookPrefix);
    if (prefix == std::string::npos)
        return false;
    const size_t program = prefix + kShaderCookPrefix.size();
    const size_t space = output.find(' ', program);
    return space != std::string::npos && space > program
           && output.compare(space, kAbsentProgram.size(), kAbsentProgram) == 0;
}

// A folder name with a character outside ASCII (a-umlaut). Unless the active code page is UTF-8,
// path::string() gives bytes that are not its UTF-8 form, or throws.
constexpr const char8_t* kFolderOutsideAscii = u8"Ordner-ä";

// A cook request with scratch files and output under `root` for interpreter tests.
GameEngine::Tools::WebWgslCookRequest MakeCookRequestUnder(const fs::path& root)
{
    GameEngine::Tools::WebWgslCookRequest request{};
    request.ShaderCookScript = fs::path("Tools") / "ShaderCook" / "shadercook.py";
    request.ScratchDir = root / "Scratch";
    request.PackagePath = root / "program.shaderpkg";
    request.DebugName = "no_python";
    return request;
}

} // namespace

// The interpreter that the cook resolves is a file that exists and runs a script. The script's
// folder name is outside ASCII, so the path reaches the interpreter only as UTF-8.
TEST(WebWgslCookInterpreter, TheResolvedInterpreterExistsAndRuns)
{
    Testing::ScopedEnvVar noOverride("GE_PYTHON", "");
    const PythonExecutableSearch search = FindPythonExecutable();
    ASSERT_FALSE(search.Executable.empty()) << search.Error;
    const fs::path& python = search.Executable;
    EXPECT_TRUE(fs::is_regular_file(python)) << PathToUtf8(python);

    TempTree dir("ge_python_runs");
    const fs::path script = dir.Root / fs::path(kFolderOutsideAscii) / "exit_zero.py";
    fs::create_directories(script.parent_path());
    std::ofstream(script) << "raise SystemExit(0)\n";
    const ShellProcessResult run = RunProcessCaptured(PathToUtf8(python), {PathToUtf8(script)});
    EXPECT_EQ(run.exitCode, 0) << PathToUtf8(python) << " did not run " << PathToUtf8(script) << ":\n" << run.output;
}

TEST(WebWgslCookInterpreter, OneInvocationGetsBothSourcesAndReportsARejectedFragment)
{
    TempTree dir("ge_cook_shader_pair");
    auto request = MakeCookRequestUnder(dir.Root);
    request.DebugName = "pair";
    request.VertexSource = "vertex";
    request.FragmentSource = "fragment";
    request.ShaderCookScript = dir.Root / "reject.py";
    std::ofstream(request.ShaderCookScript) << R"(from pathlib import Path
import sys
vertex, fragment = map(Path, sys.argv[-2:])
assert vertex.read_text() == "vertex"
assert fragment.read_text() == "fragment"
vertex.with_suffix(".wgsl").write_text("accepted")
sys.exit("rejected " + fragment.name)
)";

    std::string error;
    EXPECT_FALSE(GameEngine::Tools::CookWebWgslIntoPackage(request, error));
    EXPECT_NE(error.find("rejected pair_fs.frag"), std::string::npos) << error;
    EXPECT_TRUE(fs::exists(request.ScratchDir / "pair_vs.wgsl"));
    EXPECT_FALSE(fs::exists(request.PackagePath));
}

// Without an interpreter the cook stops before it starts anything, and its error states the fix.
TEST(WebWgslCookInterpreter, WithoutAnInterpreterTheCookErrorStatesTheFix)
{
#if defined(__APPLE__)
    GTEST_SKIP() << "macOS also searches the package-manager prefixes, so an empty PATH finds Python there";
#endif
    TempTree dir("ge_python_absent");
    Testing::ScopedEnvVar noOverride("GE_PYTHON", "");
    Testing::ScopedEnvVar emptyPath("PATH", PathToUtf8(dir.Root));

    const GameEngine::Tools::WebWgslCookRequest request = MakeCookRequestUnder(dir.Root);
    std::string error;
    EXPECT_FALSE(GameEngine::Tools::CookWebWgslIntoPackage(request, error));
    EXPECT_NE(error.find("No Python 3 interpreter found"), std::string::npos) << error;
    EXPECT_NE(error.find("set GE_PYTHON to its path"), std::string::npos) << error;
    EXPECT_FALSE(fs::exists(request.ScratchDir)) << "the cook wrote scratch files without an interpreter";
}

// A GE_PYTHON that is not a file is the cook's error, with the fix; the cook does not fall back to PATH.
TEST(WebWgslCookInterpreter, AGePythonThatIsNotAFileIsTheCookError)
{
    TempTree dir("ge_python_missing");
    const fs::path missing = dir.Root / "NoPython" / "python.exe";
    Testing::ScopedEnvVar configured("GE_PYTHON", PathToUtf8(missing));

    const GameEngine::Tools::WebWgslCookRequest request = MakeCookRequestUnder(dir.Root);
    std::string error;
    EXPECT_FALSE(GameEngine::Tools::CookWebWgslIntoPackage(request, error));
    EXPECT_NE(error.find("GE_PYTHON names " + PathToUtf8(missing) + ", which is not a file: correct it or unset it"),
              std::string::npos)
        << error;
    EXPECT_FALSE(fs::exists(request.ScratchDir)) << "the cook wrote scratch files without an interpreter";
}

// A scratch file that the cook cannot write is its error, and the error names the path as UTF-8.
TEST(WebWgslCookInterpreter, AnUnwritableScratchFileOutsideAsciiIsNamedInTheError)
{
    TempTree dir("ge_cook_unwritable");
    const fs::path interpreter = dir.Root / "python.exe";
    std::ofstream(interpreter).put('\n');
    Testing::ScopedEnvVar configured("GE_PYTHON", PathToUtf8(interpreter));
    // A file where the scratch folder's parent must be, with a name outside most code pages.
    const fs::path blocker = dir.Root / fs::path(u8"阻");
    std::ofstream(blocker).put('\n');

    GameEngine::Tools::WebWgslCookRequest request = MakeCookRequestUnder(dir.Root);
    request.ScratchDir = blocker / "Scratch";
    std::string error;
    EXPECT_FALSE(GameEngine::Tools::CookWebWgslIntoPackage(request, error));
    EXPECT_NE(error.find("cannot write " + PathToUtf8(request.ScratchDir)), std::string::npos) << error;
}

class WebMaterialVariantCook : public MaterialVariantCook
{
  protected:
    // The chain's own instrument check: shadercook.py --self-test cooks an embedded shader end
    // to end with the interpreter that the cook starts. Only an absent toolchain program skips;
    // no interpreter, or one that does not run the script, fails.
    void SetUp() override
    {
        MaterialVariantCook::SetUp();
        if (::testing::Test::IsSkipped())
            return;
        m_ShaderCookScript = fs::path(GE_RENDERER_REPO_ROOT) / "Tools" / "ShaderCook" / "shadercook.py";
        if (!fs::exists(m_ShaderCookScript))
            GTEST_SKIP() << "shadercook.py not found: " << PathToUtf8(m_ShaderCookScript);
        const PythonExecutableSearch search = FindPythonExecutable();
        ASSERT_FALSE(search.Executable.empty()) << search.Error;
        const fs::path& python = search.Executable;
        const ShellProcessResult selfTest =
            RunProcessCaptured(PathToUtf8(python), {PathToUtf8(m_ShaderCookScript), "--self-test"});
        if (selfTest.exitCode == 0)
            return;
        if (ReportsAnAbsentToolchainProgram(selfTest.output))
            GTEST_SKIP() << "A WGSL toolchain program is absent:\n" << selfTest.output;
        FAIL() << "The WGSL toolchain self-test failed with '" << PathToUtf8(python) << "' exit "
               << selfTest.exitCode << ":\n" << selfTest.output;
    }

    fs::path m_ShaderCookScript;
};

TEST_F(WebMaterialVariantCook, CompatVariantsTranslateToWgslAndServeWithoutACompiler)
{
    ScopedCompatShaderProfile compat;
    ScopedWebCacheSpirvTarget webSpirv;
    TempTree cookDir("ge_web_variant_cook");
    const CookedProject project = MakeProject(cookDir.Root, m_EngineShaderDir);

    for (const MaterialKeyword variant : {kColorVariant, kDepthVariant})
    {
        const MaterialBuildResult built = Build(project, variant);
        ASSERT_TRUE(built.success)
            << "compat cook failed for keywords " << static_cast<uint64_t>(variant) << ": "
            << (built.errors.empty() ? std::string{} : built.errors.front());
        ASSERT_FALSE(built.composedVertexSource.empty());
        ASSERT_FALSE(built.composedFragmentSource.empty());

        GameEngine::Tools::WebWgslCookRequest request{};
        request.ShaderCookScript = m_ShaderCookScript;
        request.ScratchDir = cookDir.Root / "WebCook";
        request.PackagePath = built.generatedShaderPkgPath;
        request.VertexSource = built.composedVertexSource;
        request.FragmentSource = built.composedFragmentSource;
        request.Defines = built.composedDefines;
        request.IncludeRoots = built.composedIncludeRoots;
        request.DebugName = "probe_" + std::to_string(static_cast<uint64_t>(variant));

        // tint runs inside this call and a rejection fails it, so a pass here IS
        // the "translates to valid WGSL" claim — not a proxy for it.
        std::string wgslError;
        ASSERT_TRUE(GameEngine::Tools::CookWebWgslIntoPackage(request, wgslError)) << wgslError;
    }

    // --- Run as a runtime with no compiler, which is the only mode a browser has.
    const uint64_t compilesBefore = ShaderCompileService::GetTotalCompilations();
    {
        ScopedCookOnlyRuntime cookOnly;
        for (const MaterialKeyword variant : {kColorVariant, kDepthVariant})
        {
            const MaterialBuildResult served = Build(project, variant);
            ASSERT_TRUE(served.success)
                << "web variant " << static_cast<uint64_t>(variant) << " was not served: "
                << (served.errors.empty() ? std::string{} : served.errors.front());

            // The WGSL rides the package on disk; a WGSL-ingesting device is
            // served it in place of the SPIR-V, so the package is what must
            // carry it.
            ShaderPackage pkg{};
            std::string loadError;
            ASSERT_TRUE(LoadShaderPkg(served.generatedShaderPkgPath.string(), ShaderSourceKind::Wgsl, pkg,
                                      &loadError))
                << loadError;
            ASSERT_EQ(pkg.wgslStages.count("vs"), 1u);
            ASSERT_EQ(pkg.wgslStages.count("fs"), 1u);
            const std::string vertexWgsl(pkg.stageBytes["vs"].begin(), pkg.stageBytes["vs"].end());
            const std::string fragmentWgsl(pkg.stageBytes["fs"].begin(),
                                           pkg.stageBytes["fs"].end());
            EXPECT_NE(vertexWgsl.find("@vertex"), std::string::npos);
            EXPECT_NE(fragmentWgsl.find("@fragment"), std::string::npos);
            // The push-constant block a browser rejects must have become a UBO
            // at the reserved group the backend binds its emulation buffer to.
            EXPECT_NE(vertexWgsl.find("@group(3) @binding(0)"), std::string::npos)
                << "the compat instance push constant did not become a group-3 uniform";
        }
    }
    EXPECT_EQ(ShaderCompileService::GetTotalCompilations(), compilesBefore)
        << "the web variants must be SERVED from the cooked cache, not recompiled";
}

// The batch's failure contract (WebWgslCook.h): one error per request in request order,
// a cooked request's scratch removed and its package carrying WGSL, a failed request's
// scratch kept (its error names the file there) and its package left without WGSL.
TEST_F(WebMaterialVariantCook, ABatchReportsEachFailureAtItsOwnIndexAndKeepsOnlyItsScratch)
{
    ScopedCompatShaderProfile compat;
    ScopedWebCacheSpirvTarget webSpirv;
    TempTree cookDir("ge_web_variant_batch");
    const CookedProject project = MakeProject(cookDir.Root, m_EngineShaderDir);

    const MaterialBuildResult color = Build(project, kColorVariant);
    const MaterialBuildResult depth = Build(project, kDepthVariant);
    ASSERT_TRUE(color.success);
    ASSERT_TRUE(depth.success);
    // The failing request's own package: a SPIR-V-only copy nothing else writes.
    const fs::path brokenPackage = cookDir.Root / "broken.shaderpkg";
    fs::copy_file(depth.generatedShaderPkgPath, brokenPackage);

    std::vector<GameEngine::Tools::WebWgslCookRequest> requests(3);
    const MaterialBuildResult* sources[3] = {&color, &depth, &depth};
    for (size_t i = 0; i < requests.size(); ++i)
    {
        GameEngine::Tools::WebWgslCookRequest& request = requests[i];
        request.ShaderCookScript = m_ShaderCookScript;
        request.ScratchDir = cookDir.Root / "Batch" / std::to_string(i);
        request.VertexSource = sources[i]->composedVertexSource;
        request.FragmentSource = sources[i]->composedFragmentSource;
        request.Defines = sources[i]->composedDefines;
        request.IncludeRoots = sources[i]->composedIncludeRoots;
        request.DebugName = "batch_" + std::to_string(i);
    }
    requests[0].PackagePath = color.generatedShaderPkgPath;
    requests[1].PackagePath = brokenPackage;
    requests[1].VertexSource = "#version 450\nvoid main() { this does not compile; }\n";
    requests[2].PackagePath = depth.generatedShaderPkgPath;

    const std::vector<std::string> errors = GameEngine::Tools::CookWebWgslBatch(requests, 3);

    ASSERT_EQ(errors.size(), 3u);
    EXPECT_TRUE(errors[0].empty()) << errors[0];
    EXPECT_TRUE(errors[2].empty()) << errors[2];
    EXPECT_NE(errors[1].find("batch_1_vs.vert"), std::string::npos) << errors[1];
    EXPECT_FALSE(fs::exists(requests[0].ScratchDir));
    EXPECT_TRUE(fs::exists(requests[1].ScratchDir / "batch_1_vs.vert"));
    EXPECT_FALSE(fs::exists(requests[2].ScratchDir));

    const auto wgslStageCount = [](const fs::path& path) {
        ShaderPackage pkg{};
        std::string loadError;
        EXPECT_TRUE(LoadShaderPkg(path.string(), ShaderSourceKind::SpirV, pkg, &loadError)) << loadError;
        return pkg.wgslStages.count("vs") + pkg.wgslStages.count("fs");
    };
    EXPECT_EQ(wgslStageCount(requests[0].PackagePath), 2u);
    EXPECT_EQ(wgslStageCount(requests[1].PackagePath), 0u);
    EXPECT_EQ(wgslStageCount(requests[2].PackagePath), 2u);
}

// A scratch folder whose name is outside ASCII reaches shadercook.py as written: the cook passes its
// paths to the interpreter as UTF-8.
TEST_F(WebMaterialVariantCook, AScratchFolderOutsideAsciiCooks)
{
    ScopedCompatShaderProfile compat;
    ScopedWebCacheSpirvTarget webSpirv;
    TempTree cookDir("ge_web_variant_utf8");
    const CookedProject project = MakeProject(cookDir.Root, m_EngineShaderDir);
    const MaterialBuildResult built = Build(project, kColorVariant);
    ASSERT_TRUE(built.success) << (built.errors.empty() ? std::string{} : built.errors.front());

    GameEngine::Tools::WebWgslCookRequest request{};
    request.ShaderCookScript = m_ShaderCookScript;
    request.ScratchDir = cookDir.Root / fs::path(kFolderOutsideAscii);
    request.PackagePath = built.generatedShaderPkgPath;
    request.VertexSource = built.composedVertexSource;
    request.FragmentSource = built.composedFragmentSource;
    request.Defines = built.composedDefines;
    request.IncludeRoots = built.composedIncludeRoots;
    request.DebugName = "outside_ascii";
    std::string wgslError;
    EXPECT_TRUE(GameEngine::Tools::CookWebWgslIntoPackage(request, wgslError)) << wgslError;
}

// The cook and the runtime never configure the same include roots: an editor or
// Player mounts the asset ROOT above the engine shader tree
// (MaterialBuildContext::IncludeDirs), an offline cook points straight at the
// shader tree. If the composer spelled its substituted literals against probe
// ORDER, the shallower root would win in one host and not the other, the
// composed source would differ by one #line string, and every cooked variant
// would miss by a cache key. It spells against the deepest root that names the
// file instead, so the two hosts agree.
TEST_F(MaterialVariantCook, CookedVariantsSurviveADifferentIncludeRootShape)
{
    TempTree cookDir("ge_variant_cook_roots");
    const CookedProject cooked = MakeProject(cookDir.Root, m_EngineShaderDir);
    ASSERT_TRUE(Build(cooked, kColorVariant).success);

    // The runtime shape: the shader tree's PARENT is also an include root.
    CookedProject runtime = MakeProject(cookDir.Root, m_EngineShaderDir);
    runtime.Context.IncludeDirs = {m_EngineShaderDir.parent_path()};

    const uint64_t compilesBefore = ShaderCompileService::GetTotalCompilations();
    ScopedCookOnlyRuntime cookOnly;
    const MaterialBuildResult served =
        BuildMaterialToShaderPackage(MakeDocument(), runtime.MaterialPath, "cook_probe",
                                     runtime.Context, ShaderSourceKind::SpirV, kColorVariant,
                                     VertexAttributeFlags::StandardMesh);
    ASSERT_TRUE(served.success)
        << "a host with an extra ancestor include root did not address the cooked entry: "
        << (served.errors.empty() ? std::string{} : served.errors.front());
    EXPECT_EQ(ShaderCompileService::GetTotalCompilations(), compilesBefore);
}

// Fog materials author Surfaces/gpu_fog_particles.glsl. The cook resolves that
// through --package-shaders GPUFogParticles/Shaders (the real surface). The
// editor stages the same file under Shaders/GPUFogParticles/Surfaces and leaves
// a one-line forwarder at Shaders/Surfaces/gpu_fog_particles.glsl. A runtime
// that only has the adapter tree hashes the forwarder and misses every cooked
// row; appending the staged module root as a package dir makes the two hosts
// resolve the same file.
TEST_F(MaterialVariantCook, FogMaterialCookHitsEditorStagedModuleRoot)
{
    const fs::path fogShaders =
        GameEngine::TestPaths::StagedRoot() / "Engine" / "Modules" / "GPUFogParticles" / "Shaders";
    if (!fs::exists(fogShaders / "Surfaces" / "gpu_fog_particles.glsl"))
        GTEST_SKIP() << "staged GPUFogParticles shaders not found: " << PathToUtf8(fogShaders);

    TempTree dir("ge_variant_cook_fog");
    const fs::path cacheRoot = dir.Root / ".Cache" / "Shaders";
    const fs::path materialPath = dir.Root / "Synthetic" / "fog_particles.material";
    fs::create_directories(materialPath.parent_path());

    const MaterialDocument doc = GPUFogParticles::CreateDefaultMaterial();

    MaterialBuildContext cookCtx{};
    cookCtx.AdapterShaderDir = m_EngineShaderDir;
    cookCtx.PackageShaderDirs = {fogShaders};
    cookCtx.CacheRoot = cacheRoot;

    const MaterialBuildResult cooked =
        BuildMaterialToShaderPackage(doc, materialPath, "smoke-particles", cookCtx, ShaderSourceKind::SpirV,
                                     MaterialKeyword::None, VertexAttributeFlags::StandardMesh);
    ASSERT_TRUE(cooked.success) << (cooked.errors.empty() ? std::string{} : cooked.errors.front());

    TempTree editorTree("ge_variant_cook_smoke_editor");
    const fs::path editorShaders = editorTree.Root / "Shaders";
    std::error_code copyEc;
    fs::copy(m_EngineShaderDir, editorShaders, fs::copy_options::recursive, copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();
    fs::create_directories(editorShaders / "GPUFogParticles" / "Surfaces", copyEc);
    fs::copy(fogShaders / "Surfaces", editorShaders / "GPUFogParticles" / "Surfaces",
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();

    MaterialBuildContext runtimeCtx = cookCtx;
    runtimeCtx.AdapterShaderDir = editorShaders;
    runtimeCtx.PackageShaderDirs.clear();

    {
        ScopedCookOnlyRuntime cookOnly;
        const MaterialBuildResult missed =
            BuildMaterialToShaderPackage(doc, materialPath, "Smoke Particle Emitter", runtimeCtx, ShaderSourceKind::SpirV,
                                         MaterialKeyword::None, VertexAttributeFlags::StandardMesh);
        EXPECT_FALSE(missed.success)
            << "the engine Surfaces/ forwarder must not address the cooked smoke-particles key";
    }

    AppendStagedModuleShaderDirs(editorShaders, runtimeCtx.PackageShaderDirs);
    ASSERT_FALSE(runtimeCtx.PackageShaderDirs.empty());

    const uint64_t compilesBefore = ShaderCompileService::GetTotalCompilations();
    ScopedCookOnlyRuntime cookOnly;
    const MaterialBuildResult served =
        BuildMaterialToShaderPackage(doc, materialPath, "Smoke Particle Emitter", runtimeCtx, ShaderSourceKind::SpirV,
                                     MaterialKeyword::None, VertexAttributeFlags::StandardMesh);
    ASSERT_TRUE(served.success) << (served.errors.empty() ? std::string{} : served.errors.front());
    EXPECT_EQ(ShaderCompileService::GetTotalCompilations(), compilesBefore)
        << "the editor-staged GPUFogParticles root must address the cooked entry";
}

// Tree Generator Leaves intern the same way smoke particles do: cook resolves
// Surfaces/ez_tree_leaves.glsl + the wind modifier through --package-shaders
// Packages/eztree/Assets/Shaders. A compiler-less runtime that only
// has the adapter tree cannot compose that surface at all. Staging the
// package shader tree under Shaders/EZTree and appending it as a module
// root makes intern hash the same file. Extra IncludeDirs (the editor's
// asset root) must not fork the key either — that is the cook vs runtime
// include-root shape.
// The variant cook cooks ParticleRenderMaterialShapes; an emitter's own values, textures and source material change
// no program, so a cooked shape serves each emitter's material on a runtime with no shader compiler.
TEST_F(MaterialVariantCook, ParticleShapeServesAnEmittersOwnMaterial)
{
    TempTree dir("ge_variant_cook_particles");
    MaterialBuildContext context{};
    context.AdapterShaderDir = m_EngineShaderDir;
    context.CacheRoot = dir.Root / ".Cache" / "Shaders";
    const fs::path materialPath = dir.Root / "Synthetic" / "particles.material";
    fs::create_directories(materialPath.parent_path());

    Components::ParticleRenderer renderer;
    renderer.Lighting = Components::ParticleLightingMode::Lit;
    renderer.EmissionIntensity = 3.0f;
    Particles::ParticleSheet sheet;
    sheet.Packing = Particles::ParticleSheetPacking::TopLeftRightBottomBackFront;
    sheet.LightMapA = GUID::Generate();
    sheet.LightMapB = GUID::Generate();
    sheet.Color = GUID::Generate();
    sheet.Columns = 4;
    sheet.Rows = 4;
    const MaterialDocument source = GPUFogParticles::CreateLargeFogMaterial();
    const MaterialDocument emitterMaterial = Particles::BuildParticleRenderMaterialDocument(renderer, &sheet, &source);

    // Every shape the cook writes compiles.
    const std::vector<MaterialDocument> shapes = Particles::ParticleRenderMaterialShapes();
    for (const MaterialDocument& shape : shapes)
    {
        const MaterialBuildResult cooked =
            BuildMaterialToShaderPackage(shape, materialPath, "particles", context, ShaderSourceKind::SpirV,
                                         kColorVariant, VertexAttributeFlags::StandardMesh);
        ASSERT_TRUE(cooked.success) << (cooked.errors.empty() ? std::string{} : cooked.errors.front());
    }

    const uint64_t compilesBefore = ShaderCompileService::GetTotalCompilations();
    ScopedCookOnlyRuntime cookOnly;
    const MaterialBuildResult served =
        BuildMaterialToShaderPackage(emitterMaterial, materialPath, "Particle Emitter", context, ShaderSourceKind::SpirV,
                                     kColorVariant, VertexAttributeFlags::StandardMesh);
    ASSERT_TRUE(served.success) << (served.errors.empty() ? std::string{} : served.errors.front());
    EXPECT_EQ(ShaderCompileService::GetTotalCompilations(), compilesBefore);
}

namespace
{
// ShaderMeta's abstract stage bits (MaterialBuilder::MapAbstractStagesToBackend).
constexpr uint32_t kVertexStageBit = 1u << 0;
constexpr uint32_t kFragmentStageBit = 1u << 1;

// Upper bound of the SPIR-V image-sampling opcode range starting at
// Spirv::kOpImageSampleImplicitLod (through OpImageSampleProjDrefExplicitLod).
constexpr uint32_t kOpImageSampleLast = 94;

// One function of a SPIR-V module: the sampling instructions in its body and the functions it calls,
// once per call site.
struct SpirvFunction
{
    size_t Samples = 0;
    std::vector<uint32_t> Calls;
};

struct EntryPointSampleCollector
{
    FlatMap<uint32_t, SpirvFunction> Functions;
    uint32_t Entry = 0;
    uint32_t Current = 0;

    bool Visit(uint32_t opcode, std::span<const uint32_t> operands)
    {
        if (opcode == Spirv::kOpEntryPoint && operands.size() >= 2u)
            Entry = operands[1];
        else if (opcode == Spirv::kOpFunction && operands.size() >= 2u)
            Current = operands[1];
        else if (opcode == Spirv::kOpFunctionEnd)
            Current = 0;
        else if (opcode == Spirv::kOpFunctionCall && Current != 0 && operands.size() >= 3u)
            Functions.GetOrInsert(Current).Calls.push_back(operands[2]);
        else if (opcode >= Spirv::kOpImageSampleImplicitLod && opcode <= kOpImageSampleLast && Current != 0)
            ++Functions.GetOrInsert(Current).Samples;
        return true;
    }
};

size_t SampleSitesFrom(uint32_t function, const FlatMap<uint32_t, SpirvFunction>& functions)
{
    const SpirvFunction* found = functions.Find(function);
    if (!found)
        return 0;
    size_t sites = found->Samples;
    for (const uint32_t callee : found->Calls)
        sites += SampleSitesFrom(callee, functions);
    return sites;
}

// The set-0 binding a compiled program declares under `name`, or nullptr.
const DescriptorBindingMeta* FindSetZeroBinding(const ShaderMeta& meta, const std::string& name)
{
    for (const DescriptorSetMeta& set : meta.Sets)
        for (const DescriptorBindingMeta& binding : set.Bindings)
            if (set.Set == 0u && binding.Name == name)
                return &binding;
    return nullptr;
}

// How many texture samples a SPIR-V module's entry point can take: its sampling instructions counted
// once per call path from the entry point, so a sampling helper called twice counts twice and one no
// path calls counts nothing. GLSL has no recursion, so the call graph is a tree walk.
size_t CountEntryPointSampleSites(const std::vector<uint8_t>& module)
{
    const std::optional<std::vector<uint32_t>> words = ReadSpirvWords(module);
    if (!words)
    {
        ADD_FAILURE() << "invalid SPIR-V header (" << module.size() << " bytes)";
        return 0;
    }
    EntryPointSampleCollector collector;
    const bool wellFormed =
        ForEachSpirvInstruction(*words, [&collector](uint32_t opcode, std::span<const uint32_t> operands) {
            return collector.Visit(opcode, operands);
        });
    if (!wellFormed)
    {
        ADD_FAILURE() << "malformed SPIR-V instruction stream";
        return 0;
    }
    return SampleSitesFrom(collector.Entry, collector.Functions);
}
} // namespace

// Unlit particles divide their colour and emission by the view's exposure: the vertex stage reads
// the metered scale from the view's ExposureHistory and the static scale from ViewParams, at the
// offset the C++ upload writes. Every particle's fragment stage reads the same block for the
// pre-exposure P: the forward adapter stores its scene colour at P where it writes it, as every
// shading variant does. Lit particles stay scene-linear, so their vertex stage resolves no exposure.
TEST_F(MaterialVariantCook, UnlitParticlesReadTheViewsExposure)
{
    TempTree dir("ge_variant_cook_particle_exposure");
    MaterialBuildContext context{};
    context.AdapterShaderDir = m_EngineShaderDir;
    context.CacheRoot = dir.Root / ".Cache" / "Shaders";
    const fs::path materialPath = dir.Root / "Synthetic" / "particles.material";
    fs::create_directories(materialPath.parent_path());

    Components::ParticleRenderer unlit;
    unlit.Lighting = Components::ParticleLightingMode::Unlit;
    const MaterialBuildResult unlitProgram =
        BuildMaterialToShaderPackage(Particles::BuildParticleRenderMaterialDocument(unlit, nullptr, nullptr), materialPath,
                                     "unlit particles", context, ShaderSourceKind::SpirV, kColorVariant,
                                     VertexAttributeFlags::StandardMesh);
    ASSERT_TRUE(unlitProgram.success) << (unlitProgram.errors.empty() ? std::string{} : unlitProgram.errors.front());
    const DescriptorBindingMeta* history = FindSetZeroBinding(unlitProgram.package->meta, "ExposureHistory");
    ASSERT_NE(history, nullptr) << "the unlit program must read the metered exposure";
    EXPECT_EQ(history->Binding, 47u);
    EXPECT_NE(history->StagesMask & kVertexStageBit, 0u) << "the vertex stage resolves the exposure for the draw";
    EXPECT_NE(history->StagesMask & kFragmentStageBit, 0u) << "the fragment stores its colour at the pre-exposure";
    const DescriptorBindingMeta* viewParams = FindSetZeroBinding(unlitProgram.package->meta, "ViewParams");
    ASSERT_NE(viewParams, nullptr);
    ASSERT_TRUE(viewParams->Block.has_value());
    bool exposureAtMirrorOffset = false;
    for (const Member& member : viewParams->Block->Members)
        if (member.Name == "ge_exposureParams")
            exposureAtMirrorOffset = member.Offset == offsetof(ViewParamsUBO, ge_exposureParams);
    EXPECT_TRUE(exposureAtMirrorOffset) << "ge_exposureParams where ViewParamsUploadNode writes it";

    Components::ParticleRenderer lit;
    lit.Lighting = Components::ParticleLightingMode::Lit;
    const MaterialBuildResult litProgram =
        BuildMaterialToShaderPackage(Particles::BuildParticleRenderMaterialDocument(lit, nullptr, nullptr), materialPath,
                                     "lit particles", context, ShaderSourceKind::SpirV, kColorVariant,
                                     VertexAttributeFlags::StandardMesh);
    ASSERT_TRUE(litProgram.success) << (litProgram.errors.empty() ? std::string{} : litProgram.errors.front());
    const DescriptorBindingMeta* litHistory = FindSetZeroBinding(litProgram.package->meta, "ExposureHistory");
    ASSERT_NE(litHistory, nullptr) << "the lit fragment stores its colour at the pre-exposure";
    EXPECT_NE(litHistory->StagesMask & kFragmentStageBit, 0u) << "the lit fragment stores its colour at the pre-exposure";
    EXPECT_EQ(litHistory->StagesMask & kVertexStageBit, 0u)
        << "lit particles are scene-linear: the scene's lights set their brightness, not the exposure";
}

// A particle material without a texture draws the procedural shape on the default white albedo: its
// fragment program samples no sheet, where one with a texture takes the frame fetch and, behind the
// draw's blend constant, the blended frame's.
TEST_F(MaterialVariantCook, ParticlesWithoutATextureFetchNoSheet)
{
    TempTree dir("ge_variant_cook_particle_sheet");
    MaterialBuildContext context{};
    context.AdapterShaderDir = m_EngineShaderDir;
    context.CacheRoot = dir.Root / ".Cache" / "Shaders";
    const fs::path materialPath = dir.Root / "Synthetic" / "particles.material";
    fs::create_directories(materialPath.parent_path());

    const auto fragmentSamples = [&](const Components::ParticleRenderer& renderer, const char* name)
    {
        const MaterialBuildResult program =
            BuildMaterialToShaderPackage(Particles::BuildParticleRenderMaterialDocument(renderer, nullptr, nullptr), materialPath,
                                         name, context, ShaderSourceKind::SpirV, kColorVariant,
                                         VertexAttributeFlags::StandardMesh);
        EXPECT_TRUE(program.success) << (program.errors.empty() ? std::string{} : program.errors.front());
        if (!program.package)
            return size_t{0};
        const auto fragment = program.package->stageBytes.find("fs");
        EXPECT_NE(fragment, program.package->stageBytes.end()) << name;
        return fragment == program.package->stageBytes.end() ? size_t{0} : CountEntryPointSampleSites(fragment->second);
    };
    Components::ParticleRenderer plain;
    Components::ParticleRenderer textured;
    textured.Texture.Set(GUID::Generate());
    const size_t withoutTexture = fragmentSamples(plain, "untextured particles");
    const size_t withTexture = fragmentSamples(textured, "textured particles");
    EXPECT_EQ(withTexture - withoutTexture, 2u) << "the untextured program still samples the sheet: " << withoutTexture
                                                << " samples without a texture, " << withTexture << " with one";
}

TEST_F(MaterialVariantCook, EZTreeLeafRuntimeShapeInternsFromPackageAndStagedModuleRoot)
{
    const fs::path eztreeShaders =
        fs::path(GE_RENDERER_REPO_ROOT) / "Packages" / "eztree" / "Assets" / "Shaders";
    if (!fs::exists(eztreeShaders / "Surfaces" / "ez_tree_leaves.glsl")
        || !fs::exists(eztreeShaders / "VertexModifiers" / "ez_tree_wind.glsl"))
    {
        GTEST_SKIP() << "eztree package shaders not found: " << PathToUtf8(eztreeShaders);
    }

    ScopedCompatShaderProfile compat;
    ScopedWebCacheSpirvTarget webSpirv;
    TempTree dir("ge_variant_cook_eztree_leaf");
    const fs::path cacheRoot = dir.Root / ".Cache" / "Shaders";
    const fs::path materialPath = dir.Root / "Synthetic" / "eztree_leaves.material";
    fs::create_directories(materialPath.parent_path());

    const MaterialDocument doc = EZTreeECS::MakeLeafRuntimeMaterialShape();

    MaterialBuildContext cookCtx{};
    cookCtx.AdapterShaderDir = m_EngineShaderDir;
    cookCtx.PackageShaderDirs = {eztreeShaders};
    cookCtx.CacheRoot = cacheRoot;

    const MaterialKeyword internKeywords[] = {
        MaterialKeyword::None,
        kColorVariant,
        kDepthVariant,
        kDepthVariant | MaterialKeyword::DepthOnlyFragment,
    };
    for (const MaterialKeyword keywords : internKeywords)
    {
        const MaterialBuildResult cooked =
            BuildMaterialToShaderPackage(doc, materialPath, "eztree-leaves", cookCtx, ShaderSourceKind::SpirV, keywords,
                                         VertexAttributeFlags::StandardMesh);
        ASSERT_TRUE(cooked.success) << (cooked.errors.empty() ? std::string{} : cooked.errors.front());
    }

    // Runtime A: cook's package root plus the editor asset-root IncludeDir.
    MaterialBuildContext includeRuntime = cookCtx;
    includeRuntime.IncludeDirs = {m_EngineShaderDir.parent_path()};
    {
        const uint64_t compilesBefore = ShaderCompileService::GetTotalCompilations();
        ScopedCookOnlyRuntime cookOnly;
        for (const MaterialKeyword keywords : internKeywords)
        {
            const MaterialBuildResult served =
                BuildMaterialToShaderPackage(doc, materialPath, "Tree Generator Leaves",
                                             includeRuntime, ShaderSourceKind::SpirV, keywords,
                                             VertexAttributeFlags::StandardMesh);
            ASSERT_TRUE(served.success)
                << "extra IncludeDirs must not miss the cooked leaf key: "
                << (served.errors.empty() ? std::string{} : served.errors.front());
        }
        EXPECT_EQ(ShaderCompileService::GetTotalCompilations(), compilesBefore);
    }

    // Runtime B: no package mount — only the staged Shaders/EZTree module root,
    // which is what AppendStagedModuleShaderDirs sees on wasm after preload.
    TempTree editorTree("ge_variant_cook_eztree_editor");
    const fs::path editorShaders = editorTree.Root / "Shaders";
    std::error_code copyEc;
    fs::copy(m_EngineShaderDir, editorShaders, fs::copy_options::recursive, copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();
    fs::create_directories(editorShaders / "EZTree", copyEc);
    fs::copy(eztreeShaders, editorShaders / "EZTree",
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();

    MaterialBuildContext stagedRuntime = cookCtx;
    stagedRuntime.AdapterShaderDir = editorShaders;
    stagedRuntime.PackageShaderDirs.clear();
    stagedRuntime.IncludeDirs = {editorShaders.parent_path()};
    {
        ScopedCookOnlyRuntime cookOnly;
        const MaterialBuildResult missed =
            BuildMaterialToShaderPackage(doc, materialPath, "Tree Generator Leaves", stagedRuntime, ShaderSourceKind::SpirV,
                                         kColorVariant, VertexAttributeFlags::StandardMesh);
        EXPECT_FALSE(missed.success)
            << "the adapter tree without EZTree as a module root must not intern the cooked leaf key";
    }

    AppendStagedModuleShaderDirs(editorShaders, stagedRuntime.PackageShaderDirs);
    ASSERT_FALSE(stagedRuntime.PackageShaderDirs.empty());

    const uint64_t compilesBefore = ShaderCompileService::GetTotalCompilations();
    ScopedCookOnlyRuntime cookOnly;
    for (const MaterialKeyword keywords : internKeywords)
    {
        const MaterialBuildResult served =
            BuildMaterialToShaderPackage(doc, materialPath, "Tree Generator Leaves", stagedRuntime, ShaderSourceKind::SpirV,
                                         keywords, VertexAttributeFlags::StandardMesh);
        ASSERT_TRUE(served.success)
            << "the editor-staged EZTree module root must address the cooked leaf key: "
            << (served.errors.empty() ? std::string{} : served.errors.front());
    }
    EXPECT_EQ(ShaderCompileService::GetTotalCompilations(), compilesBefore);
}

// ShaderCompilationCache::GetOrCompile does not intern the extractor's full
// document. It synthesizes surface + lighting + modifier and relies on the
// registry variant key for AlphaTest / HasVertexMod. Cook uses the full
// document. If those two hashes diverge, wasm reports "no cooked program"
// for Tree Generator Leaves even though eztree-leaves rows exist.
TEST_F(MaterialVariantCook, EZTreeLeafGetOrCompileShapeInternsCookedRows)
{
    const fs::path eztreeShaders =
        fs::path(GE_RENDERER_REPO_ROOT) / "Packages" / "eztree" / "Assets" / "Shaders";
    if (!fs::exists(eztreeShaders / "Surfaces" / "ez_tree_leaves.glsl")
        || !fs::exists(eztreeShaders / "VertexModifiers" / "ez_tree_wind.glsl"))
    {
        GTEST_SKIP() << "eztree package shaders not found: " << PathToUtf8(eztreeShaders);
    }

    ScopedCompatShaderProfile compat;
    ScopedWebCacheSpirvTarget webSpirv;
    TempTree dir("ge_variant_cook_eztree_leaf_intern");
    const fs::path cacheRoot = dir.Root / ".Cache" / "Shaders";
    const fs::path materialPath = dir.Root / "Synthetic" / "eztree_leaves.material";
    fs::create_directories(materialPath.parent_path());

    const MaterialDocument cookDoc = EZTreeECS::MakeLeafRuntimeMaterialShape();
    MaterialDocument internDoc{};
    internDoc.surfaceShader = cookDoc.surfaceShader;
    internDoc.lightingModel = cookDoc.lightingModel;
    internDoc.vertexModifier = cookDoc.vertexModifier;

    MaterialBuildContext cookCtx{};
    cookCtx.AdapterShaderDir = m_EngineShaderDir;
    cookCtx.PackageShaderDirs = {eztreeShaders};
    cookCtx.CacheRoot = cacheRoot;

    const MaterialKeyword registryBase =
        MaterialKeyword::AlphaTest | MaterialKeyword::HasVertexMod;
    const MaterialKeyword colorPass = kColorVariant | registryBase;
    const MaterialKeyword internKeywords[] = {
        MaterialKeyword::None,
        kColorVariant,
        kDepthVariant,
        kDepthVariant | MaterialKeyword::DepthOnlyFragment,
    };
    for (const MaterialKeyword keywords : internKeywords)
    {
        const MaterialBuildResult cooked =
            BuildMaterialToShaderPackage(cookDoc, materialPath, "eztree-leaves", cookCtx, ShaderSourceKind::SpirV, keywords,
                                         VertexAttributeFlags::StandardMesh);
        ASSERT_TRUE(cooked.success) << (cooked.errors.empty() ? std::string{} : cooked.errors.front());
    }

    const fs::path internPath = cacheRoot / "Synthetic" / "cache_leaf_intern.material";
    auto internOnce = [&](const char* label, MaterialDocument doc, MaterialKeyword keywords) {
        MaterialBuildContext ctx = cookCtx;
        std::vector<std::string> prepErrors;
        if (!Engine::Renderer::PrepareMaterialDocumentForShaderPackage(doc, internPath, ctx,
                                                                       prepErrors))
        {
            ADD_FAILURE() << label << " Prepare failed: "
                          << (prepErrors.empty() ? std::string{} : prepErrors.front());
            return;
        }
        const MaterialBuildResult served =
            BuildMaterialToShaderPackage(doc, internPath, "Tree Generator Leaves", ctx, ShaderSourceKind::SpirV, keywords,
                                         VertexAttributeFlags::StandardMesh);
        EXPECT_TRUE(served.success)
            << label << ": " << (served.errors.empty() ? std::string{} : served.errors.front())
            << " expected " << served.generatedShaderPkgPath;
        EXPECT_NE(served.composedFragmentSource.find("#include \"Surfaces/ez_tree_leaves.glsl\""),
                  std::string::npos)
            << label << " intern fragment must spell the authored leaf surface, not an absolute path";
        EXPECT_NE(served.composedVertexSource.find("#include \"VertexModifiers/ez_tree_wind.glsl\""),
                  std::string::npos)
            << label << " intern vertex must spell the authored wind modifier, not an absolute path";
    };

    // GetOrCompile synthesizes a surface/lighting/modifier document. Registry
    // intern stamps AlphaTest on the variant key; reconstituting Mask on the
    // synthetic doc also ORs it, so a keyword-less intern still hashes the
    // cook's Mask row.
    MaterialDocument internDocMask = internDoc;
    internDocMask.alphaMode = MaterialAlphaMode::Mask;

    ScopedCookOnlyRuntime cookOnly;
    internOnce("stripped+registryBase", internDoc, registryBase);
    internOnce("stripped+colorPass", internDoc, colorPass);
    internOnce("stripped+depthMask", internDoc,
               kDepthVariant | registryBase | MaterialKeyword::DepthOnlyFragment);
    internOnce("stripped+Mask+None", internDocMask, MaterialKeyword::None);
    internOnce("stripped+Mask+color", internDocMask, kColorVariant);
    internOnce("stripped+Mask+depthMask", internDocMask,
               kDepthVariant | MaterialKeyword::DepthOnlyFragment);
    internOnce("full+None", cookDoc, MaterialKeyword::None);
    internOnce("full+kColorVariant", cookDoc, kColorVariant);
    internOnce("full+registryBase", cookDoc, registryBase);
    internOnce("full+colorPass", cookDoc, colorPass);
    internOnce("full+depthMask", cookDoc,
               kDepthVariant | MaterialKeyword::DepthOnlyFragment);
}

TEST_F(MaterialVariantCook, EZTreeLeafInternsShippedWebEditorCache)
{
    const fs::path cacheRoot =
        fs::path(GE_RENDERER_REPO_ROOT) / "build" / "wasm-release" / "WebEditorMaterialCache";
    const fs::path eztreeShaders =
        fs::path(GE_RENDERER_REPO_ROOT) / "Packages" / "eztree" / "Assets" / "Shaders";
    if (!fs::is_directory(cacheRoot) || !fs::exists(eztreeShaders / "Surfaces" / "ez_tree_leaves.glsl"))
        GTEST_SKIP() << "shipped web editor cache not present: " << PathToUtf8(cacheRoot);

    ScopedCompatShaderProfile compat;
    ScopedWebCacheSpirvTarget webSpirv;
    const MaterialDocument cookDoc = EZTreeECS::MakeLeafRuntimeMaterialShape();
    MaterialDocument internDoc{};
    internDoc.surfaceShader = cookDoc.surfaceShader;
    internDoc.lightingModel = cookDoc.lightingModel;
    internDoc.vertexModifier = cookDoc.vertexModifier;

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = m_EngineShaderDir;
    ctx.PackageShaderDirs = {eztreeShaders};
    ctx.CacheRoot = cacheRoot;
    ctx.IncludeDirs = {m_EngineShaderDir.parent_path().parent_path().parent_path()};

    TempTree editorTree("ge_variant_cook_eztree_webcache");
    const fs::path editorShaders = editorTree.Root / "Shaders";
    std::error_code copyEc;
    fs::copy(m_EngineShaderDir, editorShaders, fs::copy_options::recursive, copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();
    fs::create_directories(editorShaders / "EZTree", copyEc);
    fs::copy(eztreeShaders, editorShaders / "EZTree",
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();

    MaterialBuildContext wasmCtx = ctx;
    wasmCtx.AdapterShaderDir = editorShaders;
    wasmCtx.PackageShaderDirs.clear();
    wasmCtx.IncludeDirs = {editorShaders.parent_path()};
    AppendStagedModuleShaderDirs(editorShaders, wasmCtx.PackageShaderDirs);

    const MaterialKeyword registryBase =
        MaterialKeyword::AlphaTest | MaterialKeyword::HasVertexMod;
    const fs::path internPath = cacheRoot / "Synthetic" / "cache_leaf_web.material";
    MaterialDocument internDocMask = internDoc;
    internDocMask.alphaMode = MaterialAlphaMode::Mask;

    auto internOnce = [&](const char* label, MaterialBuildContext internCtx, MaterialDocument doc,
                          MaterialKeyword keywords) {
        std::vector<std::string> prepErrors;
        if (!Engine::Renderer::PrepareMaterialDocumentForShaderPackage(doc, internPath, internCtx,
                                                                       prepErrors))
        {
            ADD_FAILURE() << label << " Prepare failed: "
                          << (prepErrors.empty() ? std::string{} : prepErrors.front());
            return;
        }
        const MaterialBuildResult served =
            BuildMaterialToShaderPackage(doc, internPath, "Tree Generator Leaves", internCtx, ShaderSourceKind::SpirV,
                                         keywords, VertexAttributeFlags::StandardMesh);
        const bool pkgExists =
            !served.generatedShaderPkgPath.empty() && fs::exists(served.generatedShaderPkgPath);
        EXPECT_TRUE(served.success)
            << label << ": " << (served.errors.empty() ? std::string{} : served.errors.front())
            << " expected " << served.generatedShaderPkgPath << " exists=" << pkgExists;
        if (!served.success && !served.composedDefines.empty())
        {
            std::string defs;
            for (const auto& d : served.composedDefines)
            {
                if (!defs.empty())
                    defs += " ";
                defs += d;
            }
            ADD_FAILURE() << label << " defines: " << defs;
        }
    };

    ScopedCookOnlyRuntime cookOnly;
    internOnce("cookCtx stripped registryBase", ctx, internDoc, registryBase);
    internOnce("cookCtx full None", ctx, cookDoc, MaterialKeyword::None);
    internOnce("wasmCtx stripped registryBase", wasmCtx, internDoc, registryBase);
    internOnce("wasmCtx full None", wasmCtx, cookDoc, MaterialKeyword::None);
    internOnce("wasmCtx stripped colorPass", wasmCtx, internDoc, kColorVariant | registryBase);
    internOnce("wasmCtx stripped depthMask", wasmCtx, internDoc,
               registryBase | MaterialKeyword::Instanced | MaterialKeyword::DepthOnlyFragment);
    internOnce("wasmCtx stripped color+IBL", wasmCtx, internDoc,
               kColorVariant | registryBase | MaterialKeyword::IBL);
    internOnce("wasmCtx stripped color+SSSR", wasmCtx, internDoc,
               kColorVariant | registryBase | MaterialKeyword::SSSRNormalRoughness);
    internOnce("wasmCtx stripped color+IBL+GTAO+SSSR", wasmCtx, internDoc,
               kColorVariant | registryBase | MaterialKeyword::IBL | MaterialKeyword::GTAO
                   | MaterialKeyword::SSSRNormalRoughness);
    internOnce("wasmCtx stripped Mask+None", wasmCtx, internDocMask, MaterialKeyword::None);
    internOnce("wasmCtx stripped Mask+color", wasmCtx, internDocMask, kColorVariant);

    const fs::path webShaders =
        fs::path(GE_RENDERER_REPO_ROOT) / "build" / "wasm-release" / "WebEditorShaders";
    const fs::path engineShadersSrc =
        fs::path(GE_RENDERER_REPO_ROOT) / "Engine" / "Modules" / "Rendering" / "Shaders";
    if (!fs::is_directory(webShaders) || !fs::is_directory(engineShadersSrc / "Adapters"))
        return;

    TempTree memfs("ge_variant_cook_eztree_memfs");
    const fs::path assets = memfs.Root / "Assets";
    const fs::path shaders = assets / "Shaders";
    fs::create_directories(shaders);
    fs::copy(webShaders, shaders, fs::copy_options::recursive | fs::copy_options::overwrite_existing,
             copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();
    for (const char* sub : {"Adapters", "Includes", "Surfaces"})
    {
        fs::copy(engineShadersSrc / sub, shaders / sub,
                 fs::copy_options::recursive | fs::copy_options::overwrite_existing, copyEc);
        ASSERT_FALSE(copyEc) << copyEc.message();
    }
    fs::create_directories(shaders / "EZTree");
    fs::copy(eztreeShaders, shaders / "EZTree",
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();
    fs::copy(eztreeShaders / "Surfaces" / "ez_tree_leaves.glsl",
             shaders / "Surfaces" / "ez_tree_leaves.glsl",
             fs::copy_options::overwrite_existing, copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();
    fs::create_directories(shaders / "VertexModifiers");
    fs::copy(eztreeShaders / "VertexModifiers" / "ez_tree_wind.glsl",
             shaders / "VertexModifiers" / "ez_tree_wind.glsl",
             fs::copy_options::overwrite_existing, copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();
    fs::copy(fs::path(GE_RENDERER_REPO_ROOT) / "Engine" / "Modules" / "GPUFogParticles" / "Shaders"
                 / "Surfaces",
             shaders / "GPUFogParticles" / "Surfaces",
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, copyEc);

    MaterialBuildContext memfsCtx{};
    memfsCtx.AdapterShaderDir = shaders;
    memfsCtx.CacheRoot = cacheRoot;
    memfsCtx.IncludeDirs = {assets};
    memfsCtx.ProjectRoots = {fs::path(GE_RENDERER_REPO_ROOT) / "Tools" / "Web" / "smoke-project"};
    memfsCtx.PackageShaderDirs = {eztreeShaders};
    AppendStagedModuleShaderDirs(shaders, memfsCtx.PackageShaderDirs);

    internOnce("memfs stripped registryBase", memfsCtx, internDoc, registryBase);
    internOnce("memfs stripped colorPass", memfsCtx, internDoc, kColorVariant | registryBase);
    internOnce("memfs stripped color+SSSR", memfsCtx, internDoc,
               kColorVariant | registryBase | MaterialKeyword::SSSRNormalRoughness);
    internOnce("memfs stripped color+IBL+GTAO+SSSR", memfsCtx, internDoc,
               kColorVariant | registryBase | MaterialKeyword::IBL | MaterialKeyword::GTAO
                   | MaterialKeyword::SSSRNormalRoughness);
    internOnce("memfs stripped Mask+None", memfsCtx, internDocMask, MaterialKeyword::None);
    internOnce("memfs stripped Mask+color", memfsCtx, internDocMask, kColorVariant);

    MaterialBuildContext adapterOnly = memfsCtx;
    adapterOnly.PackageShaderDirs.clear();
    AppendStagedModuleShaderDirs(shaders, adapterOnly.PackageShaderDirs);
    internOnce("adapterOnly stripped registryBase", adapterOnly, internDoc, registryBase);
    internOnce("adapterOnly stripped Mask+None", adapterOnly, internDocMask, MaterialKeyword::None);
}

// The dither/A2C grass materials are the keyworded siblings of the Blend one
// (doc.keywords = GRASS_DITHER / GRASS_A2C select the surface's alpha path).
// Same divergence class the EZTree test above pins: the wasm runtime interns a
// synthesized doc + registry keywords, the cook interns the full module doc.
// The Blend rows serve as the control — if Blend interns and Dither does not,
// the skew is in the keyword lane specifically.
TEST_F(MaterialVariantCook, TerrainGrassDitherInternsShippedWebEditorCache)
{
    const fs::path cacheRoot =
        fs::path(GE_RENDERER_REPO_ROOT) / "build" / "wasm-release" / "WebEditorMaterialCache";
    const fs::path grassShaders = fs::path(GE_RENDERER_REPO_ROOT) / "Engine" / "Modules"
                                  / "TerrainGrass" / "Shaders" / "TerrainGrass";
    const fs::path cbtShaders =
        fs::path(GE_RENDERER_REPO_ROOT) / "Engine" / "Modules" / "CBTTerrain" / "Shaders" / "CBT";
    const fs::path engineShadersSrc =
        fs::path(GE_RENDERER_REPO_ROOT) / "Engine" / "Modules" / "Rendering" / "Shaders";
    if (!fs::is_directory(cacheRoot) || !fs::is_directory(grassShaders))
        GTEST_SKIP() << "shipped web editor cache not present: " << PathToUtf8(cacheRoot);

    ScopedCompatShaderProfile compat;
    ScopedWebCacheSpirvTarget webSpirv;

    // The wasm editor's /Assets/Shaders: engine tree + the TerrainGrass and CBT
    // preload mounts (Apps/Editor/CMakeLists.txt --preload-file list).
    TempTree memfs("ge_variant_cook_grass_dither_web");
    const fs::path shaders = memfs.Root / "Assets" / "Shaders";
    std::error_code copyEc;
    fs::create_directories(shaders);
    fs::copy(engineShadersSrc, shaders,
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();
    fs::create_directories(shaders / "TerrainGrass");
    fs::copy(grassShaders, shaders / "TerrainGrass",
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();
    fs::create_directories(shaders / "CBT");
    fs::copy(cbtShaders, shaders / "CBT",
             fs::copy_options::recursive | fs::copy_options::overwrite_existing, copyEc);
    ASSERT_FALSE(copyEc) << copyEc.message();

    MaterialBuildContext wasmCtx{};
    wasmCtx.AdapterShaderDir = shaders;
    wasmCtx.CacheRoot = cacheRoot;
    wasmCtx.IncludeDirs = {shaders.parent_path()};
    AppendStagedModuleShaderDirs(shaders, wasmCtx.PackageShaderDirs);

    auto internOnce = [&](const char* label, MaterialDocument doc, MaterialKeyword keywords) {
        const fs::path internPath = cacheRoot / "Synthetic" / "cache_grass_web.material";
        MaterialBuildContext ctx = wasmCtx;
        std::vector<std::string> prepErrors;
        if (!Engine::Renderer::PrepareMaterialDocumentForShaderPackage(doc, internPath, ctx,
                                                                       prepErrors))
        {
            ADD_FAILURE() << label << " Prepare failed: "
                          << (prepErrors.empty() ? std::string{} : prepErrors.front());
            return;
        }
        const MaterialBuildResult served = BuildMaterialToShaderPackage(
            doc, internPath, label, ctx, ShaderSourceKind::SpirV, keywords, VertexAttributeFlags::None);
        EXPECT_TRUE(served.success)
            << label << ": " << (served.errors.empty() ? std::string{} : served.errors.front())
            << " expected " << served.generatedShaderPkgPath;
    };

    // What the wasm runtime asks: GetOrCompile synthesizes surface + lighting +
    // modifier + userKeywords; the registry key contributes HasVertexMod and the
    // draw contributes the world pass keywords (the cook's grass-forward row).
    const MaterialKeyword grassPass =
        TerrainGrass::kGrassMaterialKeywords | MaterialKeyword::HasVertexMod;

    auto runtimeShapeOf = [](const MaterialDocument& cookDoc) {
        MaterialDocument doc{};
        doc.surfaceShader = cookDoc.surfaceShader;
        doc.lightingModel = cookDoc.lightingModel;
        doc.vertexModifier = cookDoc.vertexModifier;
        doc.keywords = cookDoc.keywords;
        return doc;
    };

    // The per-mode document TerrainGrassRenderFeature registers, mirrored here
    // because that builder is private to the feature TU. Only the fields the cook
    // keys on are reproduced; a drift in the mode set shows up as an uncooked
    // variant at runtime, which is what the GrassDrawMode switch below guards.
    const auto grassDocFor = [](TerrainGrass::GrassDrawMode mode) {
        MaterialDocument doc{};
        doc.lightingModel = "StandardPBR";
        doc.surfaceShader = "TerrainGrass/terrain_grass_surface.glsl";
        doc.vertexModifier = "TerrainGrass/terrain_grass_vertex_modifier.glsl";
        doc.doubleSided = true;
        doc.properties["roughness"] = 0.9f;
        switch (mode)
        {
        case TerrainGrass::GrassDrawMode::Blend:
            doc.materialName = "Terrain/Grass";
            doc.alphaMode = MaterialAlphaMode::Blend;
            break;
        case TerrainGrass::GrassDrawMode::Opaque:
            doc.materialName = "Terrain/GrassOpaque";
            doc.alphaMode = MaterialAlphaMode::Opaque;
            doc.keywords = {"GRASS_OPAQUE"};
            break;
        case TerrainGrass::GrassDrawMode::Dither:
            doc.materialName = "Terrain/GrassDither";
            doc.alphaMode = MaterialAlphaMode::Opaque;
            doc.keywords = {"GRASS_DITHER"};
            break;
        case TerrainGrass::GrassDrawMode::DitherA2C:
            doc.materialName = "Terrain/GrassA2C";
            doc.alphaMode = MaterialAlphaMode::Opaque;
            doc.keywords = {"GRASS_A2C"};
            break;
        }
        return doc;
    };
    const MaterialDocument blendDoc = grassDocFor(TerrainGrass::GrassDrawMode::Blend);
    const MaterialDocument opaqueDoc = grassDocFor(TerrainGrass::GrassDrawMode::Opaque);
    const MaterialDocument ditherDoc = grassDocFor(TerrainGrass::GrassDrawMode::Dither);
    const MaterialDocument a2cDoc = grassDocFor(TerrainGrass::GrassDrawMode::DitherA2C);

    ScopedCookOnlyRuntime cookOnly;
    internOnce("blend stripped base", runtimeShapeOf(blendDoc), MaterialKeyword::None);
    internOnce("blend stripped forward", runtimeShapeOf(blendDoc), grassPass);
    internOnce("dither stripped base", runtimeShapeOf(ditherDoc), MaterialKeyword::None);
    internOnce("dither stripped forward", runtimeShapeOf(ditherDoc), grassPass);
    internOnce("a2c stripped forward", runtimeShapeOf(a2cDoc), grassPass);
    internOnce("opaque stripped forward", runtimeShapeOf(opaqueDoc), grassPass);
    internOnce("dither full forward", ditherDoc, grassPass);
    const MaterialKeyword ddgiPasses[] = {
        grassPass | MaterialKeyword::DDGI,
        grassPass | MaterialKeyword::DDGI | MaterialKeyword::GTAO,
        grassPass | MaterialKeyword::DDGI | MaterialKeyword::SSSRNormalRoughness,
        grassPass | MaterialKeyword::DDGI | MaterialKeyword::GTAO |
            MaterialKeyword::SSSRNormalRoughness,
    };
    for (const MaterialDocument* doc : {&blendDoc, &opaqueDoc, &ditherDoc, &a2cDoc})
    {
        for (const MaterialKeyword pass : ddgiPasses)
            internOnce("grass DDGI world-pass variant", runtimeShapeOf(*doc), pass);
    }
}
