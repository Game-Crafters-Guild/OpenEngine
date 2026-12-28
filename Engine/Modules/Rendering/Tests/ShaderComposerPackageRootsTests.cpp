// Package shader roots (ARC 3a / seam 3): surface and vertex-modifier
// references resolve materialDir -> MaterialBuildContext::ProjectRoots ->
// PackageShaderDirs (mount priority order) -> AdapterShaderDir, so packages
// can ship shaders without materials knowing where the files physically
// live — and shaders of
// the same relative name from different origins never share a disk-cache key
// (the composed source embeds a relocatable include spelling — the authored
// relative when an include root serves that file, else a deepest-root relative
// — and the cache key hashes the source bytes).

#include <gtest/gtest.h>

#include "Memory/AllocationCountScope.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialShaderIncludeRoots.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Source/Materials/Shader/ShaderSourceCache.h"
#include "TestUtils.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{
namespace fs = std::filesystem;

void WriteTextFile(const fs::path& p, const std::string& contents)
{
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << contents;
}

// Self-cleaning unique temp tree for fake material/package/engine roots.
struct TempTree
{
    fs::path Root;

    explicit TempTree(const char* prefix)
    {
        static std::atomic<uint32_t> counter{0};
        Root = fs::temp_directory_path() /
               (std::string(prefix) + "_" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) +
                "_" + std::to_string(counter.fetch_add(1)));
        fs::create_directories(Root);
    }
    ~TempTree()
    {
        std::error_code ec;
        fs::remove_all(Root, ec);
    }
};

std::string Norm(const fs::path& p)
{
    return p.lexically_normal().generic_string();
}
} // namespace

TEST(ShaderComposerPackageRoots, ResolutionOrder_MaterialDirThenPackagesThenEngine)
{
    TempTree tree("ge_pkg_shader_roots");
    const fs::path materialDir = tree.Root / "Materials";
    const fs::path pkgA = tree.Root / "PkgA" / "Shaders";
    const fs::path pkgB = tree.Root / "PkgB" / "Shaders";
    const fs::path engine = tree.Root / "Engine" / "Shaders";

    const char* rel = "Surfaces/dup_surface.glsl";
    WriteTextFile(materialDir / rel, "// material copy\n");
    WriteTextFile(pkgA / rel, "// pkgA copy\n");
    WriteTextFile(pkgB / rel, "// pkgB copy\n");
    WriteTextFile(engine / rel, "// engine copy\n");

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = engine;
    ctx.PackageShaderDirs = {pkgA, pkgB};

    // materialDir wins when it has the file.
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(rel, materialDir, ctx)),
              Norm(materialDir / rel));

    // Highest-priority package wins once the materialDir copy is gone.
    fs::remove(materialDir / rel);
    NotifyShaderSourcesChanged();
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(rel, materialDir, ctx)),
              Norm(pkgA / rel));

    // Package order is the context order (mount priority), not alphabetical luck.
    fs::remove(pkgA / rel);
    NotifyShaderSourcesChanged();
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(rel, materialDir, ctx)),
              Norm(pkgB / rel));

    // Engine tree is the final fallback.
    fs::remove(pkgB / rel);
    NotifyShaderSourcesChanged();
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(rel, materialDir, ctx)),
              Norm(engine / rel));

    // Nowhere found: the materialDir candidate names the concrete miss.
    fs::remove(engine / rel);
    NotifyShaderSourcesChanged();
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(rel, materialDir, ctx)),
              Norm(materialDir / rel));
}

// A material registration resolves its surface several times per frame: the answer is held, so a
// repeat touches no file, and a file that appears or disappears is seen after the next announcement.
TEST(ShaderComposerPackageRoots, AResolvedReferenceIsHeldUntilAnEditIsAnnounced)
{
    TempTree tree("ge_shader_reference_held");
    const fs::path materialDir = tree.Root / "Materials";
    const fs::path package = tree.Root / "Pkg" / "Shaders";
    const char* reference = "Surfaces/held_surface.glsl";
    WriteTextFile(package / reference, "// package copy\n");

    MaterialBuildContext context{};
    context.AdapterShaderDir = tree.Root / "Engine" / "Shaders";
    context.PackageShaderDirs = {package};
    ASSERT_EQ(Norm(ShaderComposer::ResolveShaderReference(reference, materialDir, context)), Norm(package / reference));

    fs::remove(package / reference);
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(reference, materialDir, context)), Norm(package / reference))
        << "a repeat resolution must answer from memory, not from the disk";

    NotifyShaderSourcesChanged();
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(reference, materialDir, context)), Norm(materialDir / reference))
        << "after an announcement the removed file is seen";
}

// The material directory takes part in a build exactly when something the build
// reads lives there; otherwise materials with the same references share a compile.
TEST(ShaderComposerPackageRoots, ShaderLocalDirectory_OnlyWhenAReferenceResolvesThere)
{
    TempTree tree("ge_shader_local_dir");
    const fs::path materialDir = tree.Root / "Materials";
    WriteTextFile(materialDir / "local_surface.glsl", "// beside the material\n");
    WriteTextFile(materialDir / "local_wind.glsl", "// beside the material\n");

    EXPECT_EQ(ShaderComposer::ShaderLocalDirectory("local_surface.glsl", "", materialDir), materialDir);
    EXPECT_EQ(ShaderComposer::ShaderLocalDirectory("Surfaces/standard_pbr.glsl", "local_wind.glsl", materialDir),
              materialDir)
        << "a material-local vertex modifier makes the directory part of the build";
    EXPECT_TRUE(ShaderComposer::ShaderLocalDirectory("Surfaces/standard_pbr.glsl", "", materialDir).empty())
        << "a surface found through the shader roots reads nothing from the material directory";
    EXPECT_TRUE(ShaderComposer::ShaderLocalDirectory("", "", materialDir).empty())
        << "the implicit default surface resolves through the roots too";
    EXPECT_TRUE(
        ShaderComposer::ShaderLocalDirectory((materialDir / "local_surface.glsl").string(), "", materialDir).empty())
        << "an absolute reference names its file wherever the material lives";
    EXPECT_TRUE(ShaderComposer::ShaderLocalDirectory("local_surface.glsl", "", fs::path{}).empty());

    const fs::path previewDir = tree.Root / "GraphPreview";
    fs::create_directories(previewDir);
    EXPECT_EQ(ShaderComposer::ShaderLocalDirectory("Surfaces/standard_pbr.glsl", "", previewDir), previewDir)
        << "a live preview directory changes the variant's defines (HAS_TANGENT)";
}

// What lets two materials share one compiled variant: a surface that does not
// resolve beside either material composes the same source and searches the same
// include roots wherever the materials live. Absolute references (how GUID-
// reconciled references arrive) are spelled against the include roots, so a
// material-local root would respell the surface for the material that sits next
// to it; a material-local include root would let a shared surface's #include find
// a file beside one material and not beside the other.
TEST(ShaderComposerProjectRoots, RootResolvedSurface_SameSourceAndRootsFromEveryMaterialDir)
{
    TempTree tree("ge_shared_surface_compose");
    const fs::path project = tree.Root / "Assets";
    const fs::path surface = project / "Props" / "props_surface.glsl";
    WriteTextFile(surface, "SurfaceOutput EvaluateSurface(SurfaceInput sIn) { return DefaultSurfaceOutput(); }\n");
    WriteTextFile(project / "Props" / "beside_props.glsl", "// only beside the Props materials\n");

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    ctx.ProjectRoots = {project};
    ctx.CacheRoot = tree.Root / ".Cache" / "Shaders";

    MaterialDocument doc{};
    doc.materialName = "Shared";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = surface.string();
    ShaderVariantKey key{};
    key.vertexFlags = VertexAttributeFlags::StandardMesh;
    key.lightingModel = LightingModel::kStandardPBR;

    std::vector<std::string> errors;
    const auto inside = ShaderComposer::Compose(doc, key, project / "Props", ctx, &errors);
    const auto elsewhere = ShaderComposer::Compose(doc, key, project / "Vehicles", ctx, &errors);
    for (const auto& e : errors)
        ADD_FAILURE() << e;
    ASSERT_TRUE(inside.IsValid());
    ASSERT_TRUE(elsewhere.IsValid());
    EXPECT_EQ(inside.fragmentSource, elsewhere.fragmentSource)
        << "the surface's #include must be spelled against the shader roots, not against the directory of "
           "whichever material composed it first";
    EXPECT_NE(inside.fragmentSource.find("#include \"Props/props_surface.glsl\""), std::string::npos);

    const auto built = BuildMaterialToShaderPackage(doc, project / "Props" / "crate.material", "crate", ctx,
                                                    ShaderSourceKind::SpirV, MaterialKeyword::None);
    ASSERT_FALSE(built.composedIncludeRoots.empty());
    for (const fs::path& root : built.composedIncludeRoots)
    {
        EXPECT_NE(Norm(root), Norm(project / "Props"))
            << "a surface found through the project root must not search the material's directory for includes";
    }
}

// The spelling a derived artifact records for a resolved file: by the first
// root of the same probe chain that contains it, never a machine path.
TEST(ShaderComposerPackageRoots, ShaderRootRelative_SpellsByTheFirstContainingRoot)
{
    TempTree tree("ge_shader_root_relative");
    const fs::path materialDir = tree.Root / "Materials";
    const fs::path project = tree.Root / "Project";
    const fs::path pkgA = tree.Root / "PkgA" / "Shaders";
    const fs::path engine = tree.Root / "Engine" / "Shaders";

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = engine;
    ctx.ProjectRoots = {project};
    ctx.PackageShaderDirs = {pkgA};

    EXPECT_EQ(ShaderComposer::ShaderRootRelative(materialDir / "Surfaces" / "mine.glsl", materialDir, ctx),
              "Surfaces/mine.glsl");
    EXPECT_EQ(ShaderComposer::ShaderRootRelative(project / "water.glsl", materialDir, ctx), "water.glsl");
    EXPECT_EQ(ShaderComposer::ShaderRootRelative(pkgA / "Surfaces" / "bark.glsl", materialDir, ctx),
              "Surfaces/bark.glsl");
    EXPECT_EQ(ShaderComposer::ShaderRootRelative(engine / "Adapters" / "adapter_forward.glsl", materialDir, ctx),
              "Adapters/adapter_forward.glsl");
    EXPECT_EQ(ShaderComposer::ShaderRootRelative(engine / "Adapters" / "adapter_forward.glsl", fs::path{}, ctx),
              "Adapters/adapter_forward.glsl");
    EXPECT_EQ(ShaderComposer::ShaderRootRelative(tree.Root / "Elsewhere" / "stray.glsl", materialDir, ctx),
              "stray.glsl");
}

TEST(ShaderComposerPackageRoots, ResolveShaderReference_AbsolutePathPassesThrough)
{
    TempTree tree("ge_pkg_shader_abs");
    const fs::path absolute = tree.Root / "Anywhere" / "surface.glsl";
    WriteTextFile(absolute, "// absolute\n");

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = tree.Root / "Engine";
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(absolute.string(), tree.Root, ctx)),
              Norm(absolute));
}

TEST(ShaderComposerPackageRoots, Compose_SurfaceAndModifierResolveFromPackageRoot)
{
    const auto adapterDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    TempTree tree("ge_pkg_shader_compose");
    const fs::path materialDir = tree.Root / "Materials";
    const fs::path pkgShaders = tree.Root / "Pkg" / "Assets" / "Shaders";
    fs::create_directories(materialDir);

    // The EZTree extraction shape: engine-convention references, files shipped
    // by a package instead of the engine tree.
    WriteTextFile(pkgShaders / "Surfaces" / "pkg_test_surface.glsl", "// package surface\n");
    WriteTextFile(pkgShaders / "VertexModifiers" / "pkg_test_wind.glsl",
                  "vec3 ModifyVertex(vec3 pos, InstanceData inst) { return pos; }\n");

    MaterialDocument doc{};
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/pkg_test_surface.glsl";
    doc.vertexModifier = "VertexModifiers/pkg_test_wind.glsl";

    ShaderVariantKey key{};
    key.vertexFlags = VertexAttributeFlags::StandardMesh;
    key.materialKeywords = MaterialKeyword::Instanced | MaterialKeyword::HasVertexMod;
    key.lightingModel = LightingModel::kStandardPBR;

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = adapterDir;
    ctx.PackageShaderDirs = {pkgShaders};

    std::vector<std::string> errors;
    auto result = ShaderComposer::Compose(doc, key, materialDir, ctx, &errors);
    for (const auto& e : errors)
        ADD_FAILURE() << "Compose error: " << e;
    ASSERT_TRUE(result.IsValid());

    // Both literals name the file relative to the package root that resolves
    // it — never absolutely, or the composed source (a cache key input) would
    // pin the compiled variant to this machine.
    EXPECT_NE(result.fragmentSource.find("#include \"Surfaces/pkg_test_surface.glsl\""),
              std::string::npos)
        << "surface include literal must be spelled relative to the package shader root";
    EXPECT_NE(result.vertexSource.find("#include \"VertexModifiers/pkg_test_wind.glsl\""),
              std::string::npos)
        << "vertex modifier include literal must be spelled relative to the package shader root";
    EXPECT_EQ(result.fragmentSource.find(Norm(pkgShaders.string())), std::string::npos)
        << "no absolute path may appear in the composed source";
}

TEST(ShaderComposerPackageRoots, Compose_SameReferenceFromTwoOrigins_ProducesRelocatableSource)
{
    const auto adapterDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    TempTree tree("ge_pkg_shader_origin");
    const fs::path materialDir = tree.Root / "Materials";
    const fs::path originA = tree.Root / "PkgA" / "Shaders";
    const fs::path originB = tree.Root / "PkgB" / "Shaders";
    fs::create_directories(materialDir);

    const char* rel = "Surfaces/dup_origin_surface.glsl";
    WriteTextFile(originA / rel, "// origin A\n");
    WriteTextFile(originB / rel, "// origin B\n");

    MaterialDocument doc{};
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = rel;

    ShaderVariantKey key{};
    key.vertexFlags = VertexAttributeFlags::StandardMesh;
    key.lightingModel = LightingModel::kStandardPBR;

    MaterialBuildContext ctxA{};
    ctxA.AdapterShaderDir = adapterDir;
    ctxA.PackageShaderDirs = {originA};

    MaterialBuildContext ctxB = ctxA;
    ctxB.PackageShaderDirs = {originB};

    std::vector<std::string> errors;
    auto composedA = ShaderComposer::Compose(doc, key, materialDir, ctxA, &errors);
    auto composedB = ShaderComposer::Compose(doc, key, materialDir, ctxB, &errors);
    ASSERT_TRUE(composedA.IsValid());
    ASSERT_TRUE(composedB.IsValid());

    // Composition names the file, not its location: both origins produce the
    // same bytes. What keeps the two out of one cache entry is the #include
    // closure CONTENT the key folds (ShaderCompileCacheKey.SameIncludeSpelling
    // DifferentRootContentIsADifferentKey), which is the durable discriminator —
    // an absolute literal would only have distinguished them by accident of
    // where the tree happened to sit.
    EXPECT_EQ(composedA.fragmentSource, composedB.fragmentSource);
    EXPECT_NE(composedA.fragmentSource.find("#include \"" + std::string(rel) + "\""),
              std::string::npos);
    EXPECT_EQ(composedA.fragmentSource.find(Norm(originA.string())), std::string::npos)
        << "no absolute path may appear in the composed source";
}

TEST(ShaderComposerPackageRoots, CompileCache_DistinctSourceBytes_DistinctCacheKeys)
{
    // ShaderCompileService keys the on-disk cache over the stage SOURCE BYTES
    // (among stage name/path/defines). Two compiles identical in everything but
    // the embedded include literal — exactly what two origins of a same-named
    // package shader produce — must land in different .Cache/Shaders entries.
    TempTree tree("ge_pkg_shader_cachekey");

    auto makeRequest = [&](const std::string& includeLiteralLine) {
        ShaderProgramCompileRequest req{};
        req.debugName = "origin_key_probe";
        req.baseDirectory = tree.Root;
        req.cacheRoot = tree.Root / "Cache";
        ShaderStageCompileSpec vs{};
        vs.stage = "vs";
        vs.sourcePath = tree.Root / "probe.vert"; // logical name only (identical on purpose)
        vs.inlineSource = "#version 450\n// " + includeLiteralLine + "\nvoid main() { gl_Position = vec4(0.0); }\n";
        req.stages.push_back(std::move(vs));
        return req;
    };

    ShaderProgramCompileResult resultA{};
    std::string err;
    const bool okA = ShaderCompileService::CompileProgramToCache(
        makeRequest("include \"C:/PkgA/Shaders/Surfaces/dup.glsl\""), ShaderSourceKind::SpirV, resultA, &err);
    if (!okA && err.find("shaderc is not available") != std::string::npos)
        GTEST_SKIP() << "shaderc not built into this target";
    ASSERT_TRUE(okA) << err;

    ShaderProgramCompileResult resultB{};
    ASSERT_TRUE(ShaderCompileService::CompileProgramToCache(
        makeRequest("include \"C:/PkgB/Shaders/Surfaces/dup.glsl\""), ShaderSourceKind::SpirV, resultB, &err))
        << err;

    EXPECT_NE(resultA.outputDir, resultB.outputDir)
        << "same-named shaders from different origins must never collide in .Cache/Shaders";

    // Sanity: byte-identical requests DO share an entry (the dedup half).
    ShaderProgramCompileResult resultA2{};
    ASSERT_TRUE(ShaderCompileService::CompileProgramToCache(
        makeRequest("include \"C:/PkgA/Shaders/Surfaces/dup.glsl\""), ShaderSourceKind::SpirV, resultA2, &err))
        << err;
    EXPECT_EQ(resultA.outputDir, resultA2.outputDir);
}

// ---------------------------------------------------------------------------
// Surface-shader project portability: MaterialBuildContext::ProjectRoots in
// the resolution chain, the empty-materialDir contract (an unavailable
// material asset path is never impersonated by a stand-in directory), and the
// authored-surface hard compose failure.
// ---------------------------------------------------------------------------

TEST(ShaderComposerProjectRoots, ResolutionOrder_ProjectRootBetweenMaterialDirAndPackages)
{
    TempTree tree("ge_project_shader_roots");
    const fs::path materialDir = tree.Root / "Project" / "Materials";
    const fs::path projectRoot = tree.Root / "Project";
    const fs::path pkg = tree.Root / "Pkg" / "Shaders";
    const fs::path engine = tree.Root / "Engine" / "Shaders";

    const char* rel = "dup_surface.glsl";
    WriteTextFile(materialDir / rel, "// material copy\n");
    WriteTextFile(projectRoot / rel, "// project copy\n");
    WriteTextFile(pkg / rel, "// pkg copy\n");
    WriteTextFile(engine / rel, "// engine copy\n");

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = engine;
    ctx.ProjectRoots = {projectRoot};
    ctx.PackageShaderDirs = {pkg};

    // Material asset path present: the material's own directory wins.
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(rel, materialDir, ctx)),
              Norm(materialDir / rel));

    // The live project root wins over packages once the materialDir copy is gone.
    fs::remove(materialDir / rel);
    NotifyShaderSourcesChanged();
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(rel, materialDir, ctx)),
              Norm(projectRoot / rel));

    fs::remove(projectRoot / rel);
    NotifyShaderSourcesChanged();
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(rel, materialDir, ctx)),
              Norm(pkg / rel));

    fs::remove(pkg / rel);
    NotifyShaderSourcesChanged();
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(rel, materialDir, ctx)),
              Norm(engine / rel));
}

TEST(ShaderComposerProjectRoots, EmptyMaterialDirResolvesAgainstProjectRoot)
{
    // The material's asset path is UNAVAILABLE (cache-driven compile): the
    // materialDir probe is skipped and a project-relative reference still
    // resolves against the LIVE project root — the copied-project scenario
    // where the old AdapterShaderDir stand-in silently shadowed it.
    TempTree tree("ge_project_root_no_matdir");
    const fs::path projectRoot = tree.Root / "ProjectCopy";
    const char* rel = "Materials/water_project_surface.glsl";
    WriteTextFile(projectRoot / rel, "// project surface\n");

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = tree.Root / "Engine" / "Shaders";
    ctx.ProjectRoots = {projectRoot};

    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(rel, fs::path{}, ctx)),
              Norm(projectRoot / rel));
}

TEST(ShaderComposerProjectRoots, EmptyMaterialDirMissNamesEngineCandidate)
{
    TempTree tree("ge_project_root_miss");
    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = tree.Root / "Engine" / "Shaders";

    // Nothing exists anywhere: with no material dir, the diagnostic candidate
    // is the engine-tree path (never a fabricated material dir).
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference("missing.glsl", fs::path{}, ctx)),
              Norm(ctx.AdapterShaderDir / "missing.glsl"));
}

// Code page 1252 makes a path from these bytes, so only a program with the UTF-8 code page can throw here.
TEST(ShaderComposerProjectRoots, AReferenceThatIsNotUtf8NamesNoFile)
{
    TempTree tree("ge_reference_not_utf8");
    const fs::path materialDir = tree.Root / "Materials";
    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = tree.Root / "Engine" / "Shaders";

    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference("caf\xE9.glsl", materialDir, ctx)),
              Norm(materialDir / fs::path{}));
}

TEST(ShaderComposerProjectRoots, Compose_EmptyMaterialDirResolvesAuthoredSurfaceFromProjectRoot)
{
    const auto adapterDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    TempTree tree("ge_project_root_compose");
    const fs::path projectRoot = tree.Root / "ProjectCopy";
    const char* rel = "Materials/water_portability_surface.glsl";
    WriteTextFile(projectRoot / rel,
                  "SurfaceOutput EvaluateSurface(SurfaceInput sIn) {\n"
                  "    SurfaceOutput o = DefaultSurfaceOutput();\n"
                  "    o.baseColor = Mat.uBaseColor.rgb;\n"
                  "    return o;\n"
                  "}\n");

    MaterialDocument doc{};
    doc.materialName = "WaterPortability";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = rel;

    ShaderVariantKey key{};
    key.vertexFlags = VertexAttributeFlags::StandardMesh;
    key.lightingModel = LightingModel::kStandardPBR;

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = adapterDir;
    ctx.ProjectRoots = {projectRoot};

    std::vector<std::string> errors;
    const auto result = ShaderComposer::Compose(doc, key, fs::path{}, ctx, &errors);
    for (const auto& e : errors)
        ADD_FAILURE() << "Compose error: " << e;
    ASSERT_TRUE(result.IsValid());
    const std::string authoredInclude = std::string("\"") + rel + "\"";
    EXPECT_NE(result.fragmentSource.find(authoredInclude), std::string::npos)
        << "authored surface must stay a relocatable include so intern matches the cook; "
           "shaderc finds it because ProjectRoots are compile include roots. composed:\n"
        << result.fragmentSource.substr(0, 800);
    const auto includeRoots = BuildMaterialIncludeRoots(ctx, fs::path{});
    const bool projectRootIsIncludeRoot =
        std::any_of(includeRoots.begin(), includeRoots.end(),
                    [&](const fs::path& r) { return Norm(r) == Norm(projectRoot); });
    EXPECT_TRUE(projectRootIsIncludeRoot)
        << "BuildMaterialIncludeRoots must search ProjectRoots or the authored "
           "relative include cannot compile";
}

TEST(ShaderComposerProjectRoots, Compose_AuthoredSurfaceUnresolved_FailsHard)
{
    const auto adapterDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    TempTree tree("ge_authored_surface_miss");

    MaterialDocument doc{};
    doc.materialName = "WaterFlowMissing";
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "no_such_surface_xyz.glsl";

    ShaderVariantKey key{};
    key.vertexFlags = VertexAttributeFlags::StandardMesh;
    key.lightingModel = LightingModel::kStandardPBR;

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = adapterDir;
    ctx.ProjectRoots = {tree.Root / "ProjectCopy"};

    std::vector<std::string> errors;
    const auto result = ShaderComposer::Compose(doc, key, fs::path{}, ctx, &errors);

    // Hard failure: no sources, no silent default-surface fallback.
    EXPECT_FALSE(result.IsValid());
    EXPECT_TRUE(result.fragmentSource.empty());
    ASSERT_FALSE(errors.empty());
    // The error names the material, the unresolved reference, and the roots.
    EXPECT_NE(errors[0].find("WaterFlowMissing"), std::string::npos) << errors[0];
    EXPECT_NE(errors[0].find("no_such_surface_xyz.glsl"), std::string::npos) << errors[0];
    EXPECT_NE(errors[0].find("project root"), std::string::npos) << errors[0];
}

TEST(ShaderComposerProjectRoots, Compose_UnauthoredSurfaceStillUsesDefaultSurface)
{
    // The default-surface path survives ONLY for materials that author no
    // surface at all.
    const auto adapterDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();

    MaterialDocument doc{};
    doc.materialName = "NoSurfaceAuthored";
    doc.lightingModel = "StandardPBR";

    ShaderVariantKey key{};
    key.vertexFlags = VertexAttributeFlags::StandardMesh;
    key.lightingModel = LightingModel::kStandardPBR;

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = adapterDir;

    std::vector<std::string> errors;
    const auto result = ShaderComposer::Compose(doc, key, fs::path{}, ctx, &errors);
    for (const auto& e : errors)
        ADD_FAILURE() << "Compose error: " << e;
    ASSERT_TRUE(result.IsValid());
    EXPECT_NE(result.fragmentSource.find("standard_surface.glsl"), std::string::npos);
}

// ---------------------------------------------------------------------------
// Arc 3a acceptance C: the REAL extracted eztree shaders. The engine tree no
// longer contains ez_tree_leaves/ez_tree_wind — they ship in
// Packages/eztree/Assets/Shaders — so this compose+compile succeeds ONLY
// via the package root chain, through the full production build path
// (capability detection, compose, real shaderc to SPIR-V).
// ---------------------------------------------------------------------------

#ifdef EZTREE_PACKAGE_SHADERS_DIR
TEST(ShaderComposerPackageRoots, EZTreeRealShadersComposeAndCompileFromPackageRoot)
{
    const fs::path pkgShaders(EZTREE_PACKAGE_SHADERS_DIR);
    ASSERT_TRUE(fs::is_directory(pkgShaders)) << pkgShaders;
    const auto adapterDir = GameEngine::Rendering::Tests::GetAdapterShaderDir();
    TempTree tree("ge_eztree_real_shaders");
    const fs::path materialDir = tree.Root / "Materials";
    fs::create_directories(materialDir);

    MaterialDocument doc{};
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "Surfaces/ez_tree_leaves.glsl";
    doc.vertexModifier = "VertexModifiers/ez_tree_wind.glsl";

    MaterialBuildContext ctx{};
    ctx.AdapterShaderDir = adapterDir;
    ctx.PackageShaderDirs = {pkgShaders};
    ctx.CacheRoot = tree.Root / "Cache";

    // Both engine-convention references resolve INTO the package root (the
    // engine tree has no copy to fall back to anymore).
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(doc.surfaceShader, materialDir, ctx)),
              Norm(pkgShaders / "Surfaces" / "ez_tree_leaves.glsl"));
    EXPECT_EQ(Norm(ShaderComposer::ResolveShaderReference(doc.vertexModifier, materialDir, ctx)),
              Norm(pkgShaders / "VertexModifiers" / "ez_tree_wind.glsl"));

    const auto result = BuildMaterialToShaderPackage(
        doc, materialDir / "eztree_leaves.material", "eztree_leaves", ctx, ShaderSourceKind::SpirV,
        MaterialKeyword::Instanced);
    for (const auto& e : result.errors)
    {
        if (e.find("shaderc is not available") != std::string::npos)
            GTEST_SKIP() << "shaderc not built into this target";
        ADD_FAILURE() << "Build error: " << e;
    }
    ASSERT_TRUE(result.success);
    ASSERT_NE(result.package, nullptr);
    EXPECT_NE(result.package->stageBytes.count("vs"), 0u);
    EXPECT_NE(result.package->stageBytes.count("fs"), 0u);
    EXPECT_FALSE(result.package->stageBytes.at("vs").empty());
    EXPECT_FALSE(result.package->stageBytes.at("fs").empty());
    EXPECT_NE(result.composedFragmentSource.find("#include \"Surfaces/ez_tree_leaves.glsl\""),
              std::string::npos);
    EXPECT_NE(result.composedVertexSource.find("#include \"VertexModifiers/ez_tree_wind.glsl\""),
              std::string::npos);
    EXPECT_EQ(result.composedFragmentSource.find("/Packages/"), std::string::npos);
    EXPECT_EQ(result.composedVertexSource.find("/Packages/"), std::string::npos);
}
#endif // EZTREE_PACKAGE_SHADERS_DIR

namespace
{
// The exact text of a resolved path, with a known prefix spelled as a token so that a golden
// holds on every machine. Not normalized: two spellings of one file are different answers.
struct PrefixToken
{
    std::string Prefix;
    const char* Token;
};

std::string Spelling(const fs::path& resolved, const std::vector<PrefixToken>& tokens)
{
    std::string text = resolved.generic_string();
    for (const PrefixToken& token : tokens)
    {
        if (!token.Prefix.empty() && text.starts_with(token.Prefix))
            return token.Token + text.substr(token.Prefix.size());
    }
    return text;
}

// A tree with a file under each kind of search root, and a context that searches them.
struct ReferenceTree
{
    TempTree Tree{"ge_shader_reference_forms"};
    fs::path MaterialDir = Tree.Root / "Material";
    MaterialBuildContext Context{};

    ReferenceTree()
    {
        Context.ProjectRoots = {Tree.Root / "Project"};
        Context.PackageShaderDirs = {Tree.Root / "PkgA" / "Shaders", Tree.Root / "PkgB" / "Shaders"};
        Context.AdapterShaderDir = Tree.Root / "Engine" / "Shaders";
        WriteTextFile(MaterialDir / "Surfaces/local.glsl", "// material\n");
        WriteTextFile(MaterialDir / "Surfaces/dup.glsl", "// material\n");
        WriteTextFile(Tree.Root / "Project/Surfaces/project.glsl", "// project\n");
        WriteTextFile(Tree.Root / "PkgA/Shaders/Surfaces/pkg.glsl", "// package a\n");
        WriteTextFile(Tree.Root / "PkgB/Shaders/Surfaces/pkg.glsl", "// package b\n");
        WriteTextFile(Tree.Root / "PkgB/Shaders/Surfaces/pkgb_only.glsl", "// package b\n");
        WriteTextFile(Tree.Root / "Engine/Shaders/Surfaces/engine.glsl", "// engine\n");
        WriteTextFile(Tree.Root / "Engine/Shaders/Surfaces/dup.glsl", "// engine\n");
        WriteTextFile(Tree.Root / "Engine/Shaders/Surfaces/Mixed_Case.glsl", "// engine\n");
        WriteTextFile(Tree.Root / "Engine/Other/keep.txt", "");
        WriteTextFile(Tree.Root / "Shared/up.glsl", "// shared\n");
    }
};

struct ReferenceRow
{
    std::string Reference;
    fs::path MaterialDir;
    const MaterialBuildContext* Context;
    std::string Golden;
};
} // namespace

// Each form a reference takes resolves to the exact text of its golden. The text is not
// normalized: two spellings of one file are two answers.
TEST(ShaderReferenceForms, EachFormResolvesToItsGoldenSpelling)
{
    ReferenceTree tree;
    const fs::path& root = tree.Tree.Root;
    const MaterialBuildContext& ctx = tree.Context;

    // Roots spelled with dot segments: the search finds the files through them.
    MaterialBuildContext dotted = ctx;
    dotted.PackageShaderDirs = {root / "PkgA" / "." / "Shaders", root / "PkgB" / "Shaders"};
    dotted.AdapterShaderDir = root / "Engine" / "Other" / ".." / "Shaders";

    // A root relative to the working directory: the candidate is relative and takes its absolute
    // form from the working directory.
    const fs::path relativeRoot = root.lexically_relative(fs::current_path());
    MaterialBuildContext relative{};
    relative.AdapterShaderDir = relativeRoot / "Engine" / "Shaders";

    // A wrong-case reference finds the engine file only where the volume folds case.
    std::error_code ec;
    const bool foldsCase = fs::exists(root / "ENGINE/SHADERS/SURFACES/MIXED_CASE.GLSL", ec);
    // fs::absolute removes dot segments on Windows (GetFullPathNameW) and keeps them on macOS and Linux.
    const bool absoluteNormalizes = fs::absolute(root / "x" / ".." / "y") == root / "y";

    std::vector<ReferenceRow> rows{
        {"Surfaces/local.glsl", tree.MaterialDir, &ctx, "<tree>/Material/Surfaces/local.glsl"},
        {"Surfaces/dup.glsl", tree.MaterialDir, &ctx, "<tree>/Material/Surfaces/dup.glsl"},
        {"Surfaces/dup.glsl", fs::path{}, &ctx, "<tree>/Engine/Shaders/Surfaces/dup.glsl"},
        {"Surfaces/project.glsl", tree.MaterialDir, &ctx, "<tree>/Project/Surfaces/project.glsl"},
        {"Surfaces/pkg.glsl", tree.MaterialDir, &ctx, "<tree>/PkgA/Shaders/Surfaces/pkg.glsl"},
        {"Surfaces/pkgb_only.glsl", tree.MaterialDir, &ctx, "<tree>/PkgB/Shaders/Surfaces/pkgb_only.glsl"},
        {"./Surfaces/../Surfaces/engine.glsl", tree.MaterialDir, &ctx, "<tree>/Engine/Shaders/Surfaces/engine.glsl"},
        {"../Shared/up.glsl", tree.MaterialDir, &ctx, "<tree>/Shared/up.glsl"},
        {"Surfaces/missing.glsl", tree.MaterialDir, &ctx, "<tree>/Material/Surfaces/missing.glsl"},
        {"Surfaces/missing.glsl", fs::path{}, &ctx, "<tree>/Engine/Shaders/Surfaces/missing.glsl"},
        {"./Surfaces/../missing.glsl", tree.MaterialDir, &ctx, "<tree>/Material/missing.glsl"},
        {(root / "Engine/Shaders/Surfaces/engine.glsl").string(), tree.MaterialDir, &ctx,
         "<tree>/Engine/Shaders/Surfaces/engine.glsl"},
        {(root / "Engine/Other/../Shaders/Surfaces/engine.glsl").string(), tree.MaterialDir, &ctx,
         absoluteNormalizes ? "<tree>/Engine/Shaders/Surfaces/engine.glsl"
                            : "<tree>/Engine/Other/../Shaders/Surfaces/engine.glsl"},
        {(root / "Nowhere/x.glsl").string(), tree.MaterialDir, &ctx, "<tree>/Nowhere/x.glsl"},
        {"Surfaces/engine.glsl", fs::path{}, &dotted, "<tree>/Engine/Shaders/Surfaces/engine.glsl"},
        {"Surfaces/pkg.glsl", fs::path{}, &dotted, "<tree>/PkgA/Shaders/Surfaces/pkg.glsl"},
        {"surfaces/mixed_case.GLSL", tree.MaterialDir, &ctx,
         foldsCase ? "<tree>/Engine/Shaders/surfaces/mixed_case.GLSL" : "<tree>/Material/surfaces/mixed_case.GLSL"},
    };
    // Empty where the temporary folder is on another drive than the working directory (Windows).
    if (!relativeRoot.empty())
    {
        const std::string relativePrefix = absoluteNormalizes ? "<tree>" : "<cwd>/<rel>";
        rows.push_back({"Surfaces/engine.glsl", fs::path{}, &relative, relativePrefix + "/Engine/Shaders/Surfaces/engine.glsl"});
        rows.push_back(
            {"Surfaces/local.glsl", relativeRoot / "Material", &relative, relativePrefix + "/Material/Surfaces/local.glsl"});
    }
    // A doubled separator, a trailing separator and an empty reference.
    rows.push_back({"Surfaces//engine.glsl", tree.MaterialDir, &ctx, "<tree>/Engine/Shaders/Surfaces/engine.glsl"});
    rows.push_back({(root / "Engine").string() + "//Shaders/Surfaces/engine.glsl", tree.MaterialDir, &ctx,
                    absoluteNormalizes ? "<tree>/Engine/Shaders/Surfaces/engine.glsl"
                                       : "<tree>/Engine//Shaders/Surfaces/engine.glsl"});
    rows.push_back({"Surfaces/", tree.MaterialDir, &ctx, "<tree>/Material/Surfaces/"});
    rows.push_back({"", tree.MaterialDir, &ctx, "<tree>/Material/"});
    // The first package holds a file whose name differs from the reference only in case.
    WriteTextFile(root / "PkgA/Shaders/Surfaces/Shadowed.glsl", "// package a\n");
    WriteTextFile(root / "PkgB/Shaders/Surfaces/shadowed.glsl", "// package b\n");
    rows.push_back({"Surfaces/shadowed.glsl", fs::path{}, &ctx,
                    foldsCase ? "<tree>/PkgA/Shaders/Surfaces/shadowed.glsl"
                              : "<tree>/PkgB/Shaders/Surfaces/shadowed.glsl"});
    // A root reached through a directory link keeps the text of the link.
    const fs::path linkRoot = root / "LinkToPkgB";
    fs::create_directory_symlink(root / "PkgB" / "Shaders", linkRoot, ec);
    MaterialBuildContext linked = ctx;
    linked.PackageShaderDirs = {linkRoot};
    if (!ec)
        rows.push_back({"Surfaces/pkgb_only.glsl", fs::path{}, &linked, "<tree>/LinkToPkgB/Surfaces/pkgb_only.glsl"});

    const std::vector<PrefixToken> tokens{{root.generic_string(), "<tree>"},
                                          {(fs::current_path() / relativeRoot).generic_string(), "<cwd>/<rel>"}};
    for (const ReferenceRow& row : rows)
    {
        const fs::path resolved = ShaderComposer::ResolveShaderReference(row.Reference, row.MaterialDir, *row.Context);
        EXPECT_EQ(Spelling(resolved, tokens), row.Golden)
            << row.Reference << " from '" << row.MaterialDir.generic_string() << "'";
    }
}

// Contexts with the same number of roots but other roots, a context changed between two
// resolves and a resolve on a new thread each search their own roots.
TEST(ShaderReferenceForms, EachResolveSearchesTheRootsOfItsOwnContext)
{
    ReferenceTree tree;
    const fs::path& root = tree.Tree.Root;
    WriteTextFile(root / "Engine2/Shaders/Surfaces/engine.glsl", "// second engine\n");
    MaterialBuildContext second = tree.Context;
    second.AdapterShaderDir = root / "Engine2" / "Shaders";
    const fs::path inFirst = root / "Engine/Shaders/Surfaces/engine.glsl";
    const fs::path inSecond = root / "Engine2/Shaders/Surfaces/engine.glsl";
    const std::string reference = "Surfaces/engine.glsl";

    EXPECT_EQ(ShaderComposer::ResolveShaderReference(reference, {}, tree.Context), inFirst);
    EXPECT_EQ(ShaderComposer::ResolveShaderReference(reference, {}, second), inSecond);
    EXPECT_EQ(ShaderComposer::ResolveShaderReference(reference, {}, tree.Context), inFirst);

    MaterialBuildContext changed = tree.Context;
    EXPECT_EQ(ShaderComposer::ResolveShaderReference(reference, {}, changed), inFirst);
    changed.AdapterShaderDir = second.AdapterShaderDir;
    EXPECT_EQ(ShaderComposer::ResolveShaderReference(reference, {}, changed), inSecond);

    // The same count of roots with the packages swapped, then with another project root.
    const std::string inPackages = "Surfaces/pkg.glsl";
    MaterialBuildContext swapped = tree.Context;
    std::swap(swapped.PackageShaderDirs[0], swapped.PackageShaderDirs[1]);
    EXPECT_EQ(ShaderComposer::ResolveShaderReference(inPackages, {}, tree.Context), root / "PkgA/Shaders" / inPackages);
    EXPECT_EQ(ShaderComposer::ResolveShaderReference(inPackages, {}, swapped), root / "PkgB/Shaders" / inPackages);
    WriteTextFile(root / "Project2" / inPackages, "// second project\n");
    MaterialBuildContext otherProject = tree.Context;
    otherProject.ProjectRoots = {root / "Project2"};
    EXPECT_EQ(ShaderComposer::ResolveShaderReference(inPackages, {}, otherProject), root / "Project2" / inPackages);

    fs::path onOtherThread;
    std::thread worker([&] { onOtherThread = ShaderComposer::ResolveShaderReference(reference, {}, second); });
    worker.join();
    EXPECT_EQ(onOtherThread, inSecond);
}

#if defined(_WIN32)
// On Windows the memo signature of a root that is not valid UTF-16 throws. A second resolve with
// those roots throws again or searches them: it never answers from the roots of the resolve before.
TEST(ShaderReferenceForms, AResolveAfterAFailedRootListSearchesItsOwnRoots)
{
    ReferenceTree tree;
    const fs::path& root = tree.Tree.Root;
    WriteTextFile(root / "Engine2/Shaders/Surfaces/engine.glsl", "// second engine\n");
    std::wstring unpairedName = L"Pkg";
    unpairedName.push_back(static_cast<wchar_t>(0xD800));
    MaterialBuildContext unconvertible = tree.Context;
    unconvertible.PackageShaderDirs = {root / unpairedName};
    unconvertible.AdapterShaderDir = root / "Engine2" / "Shaders";
    const std::string reference = "Surfaces/engine.glsl";

    EXPECT_EQ(ShaderComposer::ResolveShaderReference(reference, {}, tree.Context),
              root / "Engine/Shaders/Surfaces/engine.glsl");
    EXPECT_ANY_THROW(ShaderComposer::ResolveShaderReference(reference, {}, unconvertible));
    try
    {
        EXPECT_EQ(ShaderComposer::ResolveShaderReference(reference, {}, unconvertible),
                  root / "Engine2/Shaders/Surfaces/engine.glsl");
    }
    catch (const std::exception&)
    {
        SUCCEED() << "the second resolve threw again";
    }
}
#endif

#if !defined(_WIN32)
namespace
{
// The requests of one resolve of a held reference; the resolve must give `answer`.
std::uint64_t ResolveRequests(const std::string& reference, const fs::path& dir, const MaterialBuildContext& ctx,
                              const fs::path& answer)
{
    const GameEngine::Memory::AllocationCountScope count(GameEngine::Memory::CountWindow::ThisThread);
    const fs::path resolved = ShaderComposer::ResolveShaderReference(reference, dir, ctx);
    const std::uint64_t requests = count.Count();
    EXPECT_EQ(resolved, answer);
    return requests;
}

// The requests of the cache's own lookup of a held reference (ShaderSourceCache::Resolve).
std::uint64_t CacheLookupRequests(const std::string& reference, const fs::path& dir, const MaterialBuildContext& ctx)
{
    std::vector<fs::path> roots = ctx.ProjectRoots;
    roots.insert(roots.end(), ctx.PackageShaderDirs.begin(), ctx.PackageShaderDirs.end());
    roots.push_back(ctx.AdapterShaderDir);
    const std::string signature = ShaderSourceCache::MakeRootsSignature(roots);
    const GameEngine::Memory::AllocationCountScope count(GameEngine::Memory::CountWindow::ThisThread);
    const ShaderSourceCache::ResolutionPtr resolution =
        ShaderSourceCache::Get().Resolve(dir, roots, signature, reference);
    const std::uint64_t requests = count.Count();
    EXPECT_NE(resolution, nullptr);
    return requests;
}

// A resolve whose answer the cache holds asks for memory only for the cache's lookup and the
// path it returns.
void ExpectHeldReferenceRequests()
{
    // Roots, a directory and a reference longer than the small-string capacity, as a project's are.
    TempTree tree("ge_shader_reference_requests");
    MaterialBuildContext ctx{};
    ctx.ProjectRoots = {tree.Root / "ProjectWithALongName" / "Assets"};
    ctx.PackageShaderDirs = {tree.Root / "Packages" / "package_number_0" / "Shaders",
                             tree.Root / "Packages" / "package_number_1" / "Shaders"};
    ctx.AdapterShaderDir = tree.Root / "Engine" / "Shaders";
    const std::string reference = "Surfaces/a_surface_with_a_long_name.glsl";
    WriteTextFile(ctx.AdapterShaderDir / reference, "// surface\n");
    const fs::path materialDir = tree.Root / "Materials" / "AMaterialWithALongName";
    fs::create_directories(materialDir);

    // The first resolves probe the files; the cache holds their answers. The first surface
    // resolve of the process also makes its held default surface name.
    const fs::path answer = ShaderComposer::ResolveShaderReference(reference, fs::path{}, ctx);
    ASSERT_EQ(answer, ctx.AdapterShaderDir / reference);
    ASSERT_EQ(ShaderComposer::ResolveShaderReference(reference, materialDir, ctx), answer);
    ASSERT_EQ(ShaderComposer::ResolveSurfaceShaderPath(reference, fs::path{}, ctx), answer);

    const std::uint64_t known = ResolveRequests(reference, fs::path{}, ctx, answer);
    const std::uint64_t again = ResolveRequests(reference, fs::path{}, ctx, answer);
    const std::uint64_t withDirectory = ResolveRequests(reference, materialDir, ctx, answer);
    std::uint64_t surface = 0;
    {
        const GameEngine::Memory::AllocationCountScope count(GameEngine::Memory::CountWindow::ThisThread);
        const fs::path resolved = ShaderComposer::ResolveSurfaceShaderPath(reference, fs::path{}, ctx);
        surface = count.Count();
        EXPECT_EQ(resolved, answer);
    }
    const std::uint64_t lookup = CacheLookupRequests(reference, fs::path{}, ctx);
    const std::uint64_t lookupWithDirectory = CacheLookupRequests(reference, materialDir, ctx);
    constexpr std::uint64_t kReturnedPath = 1;
    EXPECT_EQ(known, lookup + kReturnedPath) << "a held reference";
    EXPECT_EQ(again, lookup + kReturnedPath) << "the same reference again";
    EXPECT_EQ(withDirectory, lookupWithDirectory + kReturnedPath) << "a held reference from a material directory";
    EXPECT_EQ(surface, lookup + kReturnedPath) << "an authored surface";
    ::testing::Test::RecordProperty("RequestsHeld", std::to_string(known));
    ::testing::Test::RecordProperty("RequestsAgain", std::to_string(again));
    ::testing::Test::RecordProperty("RequestsWithDirectory", std::to_string(withDirectory));
    ::testing::Test::RecordProperty("RequestsSurface", std::to_string(surface));
    ::testing::Test::RecordProperty("CacheLookup", std::to_string(lookup));
    ::testing::Test::RecordProperty("CacheLookupWithDirectory", std::to_string(lookupWithDirectory));
}
} // namespace
#endif

TEST(ShaderReferenceRequests, AHeldReferenceAsksOnlyForTheCacheLookupAndThePathItReturns)
{
#if !defined(_WIN32)
    ExpectHeldReferenceRequests();
#else
    GTEST_SKIP() << "On Windows the answer keeps the spelling of fs::absolute, which asks for its own buffers.";
#endif
}
