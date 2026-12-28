// The material build's road when the engine's shader tree is only in the game's packed file. The same tree is first
// loose and then only in the packed file at the same place, so each answer of the packed arm must equal the loose
// arm's: on "no", most probes of the road give another answer, not a failure.

#include "../../Engine/Source/Core/EngineShaderPath.h"
#include "Assets/AssetManager.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/StagedAssetCook.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/PackageShaderDirs.h"
#include "FileSystem/Content/ContentArchive.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialShaderIncludeRoots.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "ScopedShippedContent.h"
#include "StagedTestPaths.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

enum class MountShape
{
    Packaged,     // No 'editor' source: the engine's tree is the project mount's Shaders folder.
    // The development form: an 'editor' source holds the engine's tree, the project has a Shaders folder of its own,
    // and no .assetmanifest is written, so the asset manager starts as the Editor starts it.
    StagedEditor,
};

void WriteText(const fs::path& file, const std::string& text)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

std::vector<std::uint8_t> ReadBytes(const fs::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The path as the two arms compare it: both arms spell their paths from the same roots.
std::string Text(const fs::path& path)
{
    return PathToUtf8(path.lexically_normal());
}

// True when `a` and `b` name one place, also through a link in the temporary folder's path.
bool SamePlace(const fs::path& a, const fs::path& b)
{
    std::error_code ec;
    return fs::weakly_canonical(a, ec).lexically_normal() == fs::weakly_canonical(b, ec).lexically_normal();
}

bool Holds(const std::vector<fs::path>& paths, const fs::path& path)
{
    return std::ranges::any_of(paths, [&](const fs::path& entry) { return SamePlace(entry, path); });
}

// The asset manager that the engine's shader resolve asks for a package load by name, as the engine installs it.
AssetManager* s_ResolveAssets = nullptr;
fs::path ResolveEngineShader(const fs::path& name)
{
    return Detail::ResolveEngineShaderPath(*s_ResolveAssets, name);
}

// A surface that composes: each made surface file holds it.
constexpr const char* kSurfaceText =
    "SurfaceOutput EvaluateSurface(SurfaceInput sIn)\n{\n    return DefaultSurfaceOutput();\n}\n";

// A material's program key; empty when the key failed, with the first error.
struct ProgramKey
{
    std::string Key;
    std::string Error;
};

MaterialDocument Document(const std::string& surface, const std::string& modifier = {})
{
    MaterialDocument document{};
    document.materialName = "RoadProbe";
    document.lightingModel = "StandardPBR";
    document.surfaceShader = surface;
    document.vertexModifier = modifier;
    return document;
}

// What one arm derives and resolves on the material build's road.
struct Arm
{
    Rendering::MaterialBuildContext Context;
    fs::path PackageSurface; // Surfaces/package_probe.glsl, resolved
    fs::path ModuleSurface;  // Surfaces/module_probe.glsl, resolved
    std::vector<fs::path> IncludeRoots; // BuildMaterialIncludeRoots(Context, {})
    ProgramKey KA; // no surface authored: the default surface
    ProgramKey KB; // Surfaces/package_probe.glsl
    ProgramKey KC; // Surfaces/module_probe.glsl
    ProgramKey KD; // local_probe.glsl, beside its material
    ProgramKey KE; // the default surface with VertexModifiers/output_probe.glsl, an inout VertexOutput modifier
    ProgramKey KF; // a surface authored from the project root
};

class MaterialRoadFromPackedContent : public testing::Test
{
  protected:
    void SetUp() override
    {
        m_Staged = TestPaths::StagedRenderingShadersDir();
        if (!fs::is_directory(m_Staged / "Adapters"))
            GTEST_SKIP() << "no staged shader tree at '" << PathToUtf8(m_Staged) << "'";
        m_Root = fs::temp_directory_path() /
                 ("ge_material_road_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        m_Game = m_Root / "Game";
    }

    void TearDown() override
    {
        m_Assets.Shutdown();
        m_Packed.reset();
        Rendering::NotifyShaderSourcesChanged();
        std::error_code ec;
        fs::remove_all(m_Root, ec);
    }

    // The engine's shader tree: the adapter folder of the shape.
    fs::path EngineTree() const
    {
        return m_Shape == MountShape::Packaged ? m_Game / "Assets" / "Shaders" : m_Game / "Editor" / "Shaders";
    }
    fs::path ProbePack() const { return m_Game / "Packages" / "probe-pack" / "Assets"; }
    // A package whose EMPTY Shaders folder stays on disk in both arms.
    fs::path DecoyPack() const { return m_Game / "Packages" / "decoy-pack" / "Assets"; }
    fs::path MaterialFolder() const { return m_Game / "Assets" / "Materials"; }

    // The loose arm: a copy of the staged tree's text sources as the engine's tree, one made file a probe, and the
    // asset manager started on it with nothing mounted.
    void WriteLooseTree(MountShape shape)
    {
        m_Shape = shape;
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator(m_Staged))
        {
            const fs::path extension = entry.path().extension();
            if (!entry.is_regular_file() || extension == ".spv" || extension == ".shaderpkg")
                continue;
            const fs::path target = EngineTree() / entry.path().lexically_relative(m_Staged);
            fs::create_directories(target.parent_path());
            fs::copy_file(entry.path(), target);
        }
        WriteText(ProbePack() / "Shaders" / "Surfaces" / "package_probe.glsl", kSurfaceText);
        WriteText(EngineTree() / "Probe" / "Surfaces" / "module_probe.glsl", kSurfaceText);
        WriteText(EngineTree() / "Lower" / "surfaces" / "lower_probe.glsl", kSurfaceText);
        WriteText(EngineTree() / "VertexModifiers" / "output_probe.glsl", "void ModifyVertex(inout VertexOutput v) {}\n");
        WriteText(MaterialFolder() / "local_probe.glsl", kSurfaceText);
        if (m_Shape == MountShape::StagedEditor)
            WriteText(m_Game / "Assets" / "Shaders" / "Surfaces" / "project_probe.glsl", kSurfaceText);
        else
            WriteText(m_Game / "Assets" / ".assetmanifest", "{}");
        fs::create_directories(DecoyPack() / "Shaders");
        Rendering::NotifyShaderSourcesChanged();
        StartAssets("loose.assetdb");
    }

    // The folders of shader files that the packed arm takes off the disk, and the made files outside them.
    std::vector<fs::path> ShaderFolders() const
    {
        std::vector<fs::path> folders{EngineTree(), ProbePack() / "Shaders"};
        if (m_Shape == MountShape::StagedEditor)
            folders.push_back(m_Game / "Assets" / "Shaders");
        return folders;
    }
    std::vector<fs::path> MadeFilesOutsideTheFolders() const { return {MaterialFolder() / "local_probe.glsl"}; }

    // The packed arm: every shader folder and made file moves into a packed file mounted alone at the game's folder,
    // as a shipped run mounts it. The shader source cache's memo of the loose arm is dropped, and the asset manager
    // starts again, so its resolve memo is new.
    void MoveShadersIntoThePackedFile()
    {
        m_Assets.Shutdown();
        FileSystem::ScopedShippedContent::Files files;
        std::vector<fs::path> moved = MadeFilesOutsideTheFolders();
        for (const fs::path& folder : ShaderFolders())
        {
            for (const fs::directory_entry& entry : fs::recursive_directory_iterator(folder))
            {
                if (entry.is_regular_file())
                    moved.push_back(entry.path());
            }
        }
        for (const fs::path& file : moved)
            files.emplace_back(PathToUtf8(file.lexically_relative(m_Game)), ReadBytes(file));
        for (const fs::path& folder : ShaderFolders())
            fs::remove_all(folder);
        for (const fs::path& file : MadeFilesOutsideTheFolders())
            fs::remove(file);
        m_Packed.emplace(m_Root / "Content.gepak", m_Game, files);
        Rendering::NotifyShaderSourcesChanged();
        StartAssets("packed.assetdb");
    }

    // The export's arm: the export's own pack (PackStagedContent, no manifest entry) packs the game folder, and its
    // packed file is mounted alone at the game's folder, as a shipped run mounts it.
    void ExportTheGame()
    {
        m_Assets.Shutdown();
        std::string error;
        ASSERT_TRUE(PackStagedContent(m_Game, AssetManifest{}, {}, {}, error)) << error;
        m_Packed.emplace(m_Game / FileSystem::kContentArchiveFileName, m_Game);
        Rendering::NotifyShaderSourcesChanged();
        StartAssets("exported.assetdb");
    }

    // The package `name` as an engine program loads it: by name, through the engine's shader resolve.
    bool LoadEnginePackage(const char* name, Rendering::ShaderPackage& package, std::string& error)
    {
        s_ResolveAssets = &m_Assets;
        const Rendering::Utils::ShaderPathResolverFunc previous = Rendering::Utils::GetShaderPathResolver();
        Rendering::Utils::SetShaderPathResolver(&ResolveEngineShader);
        const bool loaded = Rendering::LoadShaderPkg(name, Rendering::ShaderSourceKind::SpirV, package, &error);
        Rendering::Utils::SetShaderPathResolver(previous);
        s_ResolveAssets = nullptr;
        return loaded;
    }

    // P0: no folder and no file of the packed tree is on disk; the decoy's empty folder is.
    void ExpectNoShaderFileOnDisk() const
    {
        for (const fs::path& folder : ShaderFolders())
            EXPECT_FALSE(fs::exists(folder)) << PathToUtf8(folder);
        for (const fs::path& file : MadeFilesOutsideTheFolders())
            EXPECT_FALSE(fs::exists(file)) << PathToUtf8(file);
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator(m_Game))
            EXPECT_NE(entry.path().extension(), ".glsl") << PathToUtf8(entry.path());
        EXPECT_TRUE(fs::is_directory(DecoyPack() / "Shaders"));
    }

    // The material build context of the mount as it is: its source roots, and the test's shader cache folder.
    Rendering::MaterialBuildContext TakeContext() const
    {
        Rendering::MaterialBuildContext context;
        FillMaterialSourceRoots(m_Assets, context);
        context.CacheRoot = m_Root / "ShaderCache";
        return context;
    }

    Arm TakeArm() const
    {
        Arm arm;
        arm.Context = TakeContext();
        arm.PackageSurface = Resolve("Surfaces/package_probe.glsl", arm.Context);
        arm.ModuleSurface = Resolve("Surfaces/module_probe.glsl", arm.Context);
        arm.IncludeRoots = Rendering::BuildMaterialIncludeRoots(arm.Context, {});
        arm.KA = KeyOf(Document(""), arm.Context);
        arm.KB = KeyOf(Document("Surfaces/package_probe.glsl"), arm.Context);
        arm.KC = KeyOf(Document("Surfaces/module_probe.glsl"), arm.Context);
        arm.KD = KeyOf(Document("local_probe.glsl"), arm.Context);
        arm.KE = KeyOf(Document("", "VertexModifiers/output_probe.glsl"), arm.Context);
        arm.KF = KeyOf(Document(m_Shape == MountShape::StagedEditor ? "Shaders/Surfaces/project_probe.glsl"
                                                                    : "Shaders/Surfaces/standard_surface.glsl"),
                       arm.Context);
        return arm;
    }

    // C1: the adapter folder. C2, C2b, C3: a package's, the project mount's own and a module's shader folder are
    // package shader folders. RB, RC: a package's and a module's surface resolve in them. C4, C5: the adapters' and
    // the includes' folders are include roots. KA to KF: each material's program key is the loose arm's.
    void ExpectTheSameRoad(const Arm& loose, const Arm& packed) const
    {
        const fs::path packageShaders = ProbePack() / "Shaders";
        const fs::path projectShaders = m_Game / "Assets" / "Shaders";
        const fs::path moduleShaders = EngineTree() / "Probe";
        ASSERT_TRUE(SamePlace(loose.Context.AdapterShaderDir, EngineTree()))
            << "the loose arm: " << PathToUtf8(loose.Context.AdapterShaderDir);
        ASSERT_TRUE(Holds(loose.Context.PackageShaderDirs, packageShaders) &&
                    Holds(loose.Context.PackageShaderDirs, projectShaders) &&
                    Holds(loose.Context.PackageShaderDirs, moduleShaders));
        ASSERT_TRUE(SamePlace(loose.PackageSurface, packageShaders / "Surfaces" / "package_probe.glsl") &&
                    SamePlace(loose.ModuleSurface, moduleShaders / "Surfaces" / "module_probe.glsl"));
        ASSERT_TRUE(Holds(loose.IncludeRoots, EngineTree() / "Adapters") &&
                    Holds(loose.IncludeRoots, EngineTree() / "Includes"));
        for (const ProgramKey* key : {&loose.KA, &loose.KB, &loose.KC, &loose.KD, &loose.KE, &loose.KF})
            ASSERT_FALSE(key->Key.empty()) << "the loose arm: " << key->Error;

        EXPECT_EQ(Text(packed.Context.AdapterShaderDir), Text(loose.Context.AdapterShaderDir));
        EXPECT_TRUE(Holds(packed.Context.PackageShaderDirs, packageShaders));
        EXPECT_TRUE(Holds(packed.Context.PackageShaderDirs, projectShaders));
        EXPECT_TRUE(Holds(packed.Context.PackageShaderDirs, moduleShaders));
        // A module whose Surfaces folder is in other letters is a module where the volume ignores letter case.
        const fs::path lowerModule = EngineTree() / "Lower";
        const bool lowerIsModule = kDefaultVolumeLetterCase == PathLetterCase::Ignored;
        EXPECT_EQ(Holds(loose.Context.PackageShaderDirs, lowerModule), lowerIsModule);
        EXPECT_EQ(Holds(packed.Context.PackageShaderDirs, lowerModule), lowerIsModule);
        EXPECT_EQ(Text(packed.PackageSurface), Text(loose.PackageSurface));
        EXPECT_EQ(Text(packed.ModuleSurface), Text(loose.ModuleSurface));
        EXPECT_TRUE(Holds(packed.IncludeRoots, EngineTree() / "Adapters"));
        EXPECT_TRUE(Holds(packed.IncludeRoots, EngineTree() / "Includes"));
        EXPECT_EQ(packed.KA.Key, loose.KA.Key) << packed.KA.Error;
        EXPECT_EQ(packed.KB.Key, loose.KB.Key) << packed.KB.Error;
        EXPECT_EQ(packed.KC.Key, loose.KC.Key) << packed.KC.Error;
        EXPECT_EQ(packed.KD.Key, loose.KD.Key) << packed.KD.Error;
        EXPECT_EQ(packed.KE.Key, loose.KE.Key) << packed.KE.Error;
        EXPECT_EQ(packed.KF.Key, loose.KF.Key) << packed.KF.Error;
    }

    void ExpectTheSameRoadFromThePackedFile(MountShape shape)
    {
        ASSERT_NO_FATAL_FAILURE(WriteLooseTree(shape));
        const Arm loose = TakeArm();
        ASSERT_NO_FATAL_FAILURE(MoveShadersIntoThePackedFile());
        ExpectNoShaderFileOnDisk();
        ExpectTheSameRoad(loose, TakeArm());
    }

    // Each surface of the engine's tree and of its module, as a material names it: Surfaces/<file>.
    std::vector<std::string> EngineSurfaces() const
    {
        std::vector<std::string> surfaces;
        for (const fs::path& folder : {EngineTree() / "Surfaces", EngineTree() / "Probe" / "Surfaces"})
        {
            for (const fs::directory_entry& entry : fs::directory_iterator(folder))
            {
                if (entry.path().extension() == ".glsl")
                    surfaces.push_back("Surfaces/" + PathToUtf8(entry.path().filename()));
            }
        }
        std::ranges::sort(surfaces);
        return surfaces;
    }

    std::vector<ProgramKey> KeysOf(const std::vector<std::string>& surfaces) const
    {
        const Rendering::MaterialBuildContext context = TakeContext();
        std::vector<ProgramKey> keys;
        for (const std::string& surface : surfaces)
            keys.push_back(KeyOf(Document(surface), context));
        return keys;
    }

    // True when a material system given `context` passes its readiness test: the declared properties are null while
    // it fails.
    bool IsReady(const Rendering::MaterialBuildContext& context) const
    {
        Engine::Renderer::MaterialSystem materials;
        materials.SetMaterialBuildContext(context);
        return materials.ResolveDeclaredProperties(MaterialDocument{}, MaterialFolder() / "probe.material") != nullptr;
    }

    // The program key of an Ocean program, asked in the form the Ocean module compiles it (OceanFFT::CompilePipelines):
    // the stage named under the module's folder as `baseDirectory`, its "Ocean/..." includes found from the shader root.
    ProgramKey OceanProgramKey() const
    {
        Rendering::ShaderProgramCompileRequest request{};
        request.debugName = "ocean_fft_spectrum_init";
        request.baseDirectory = EngineTree() / "Ocean";
        request.cacheRoot = m_Root / "Cache";
        request.includeDirs = {EngineTree()};
        request.stages = {{"cs", "ocean_fft_spectrum_init.comp", "main", {}}};
        ProgramKey result;
        if (!Rendering::ShaderCompileService::ComputeProgramKey(request, result.Key, &result.Error))
            result.Key.clear();
        return result;
    }

  private:
    void StartAssets(const char* registryFile)
    {
        ASSERT_TRUE(m_Assets.Initialize(m_Game / "Assets", nullptr, m_Root / registryFile, m_Root / "Cache"));
        AssetSourceDesc source{};
        if (m_Shape == MountShape::StagedEditor)
        {
            source.Alias = std::string(kAssetSourceAliasEditor);
            source.Root = m_Game / "Editor";
            ASSERT_TRUE(m_Assets.RegisterSource(source));
        }
        source.Alias = "probe-pack";
        source.Root = ProbePack();
        ASSERT_TRUE(m_Assets.RegisterSource(source));
        source.Alias = "decoy-pack";
        source.Root = DecoyPack();
        ASSERT_TRUE(m_Assets.RegisterSource(source));
    }

    fs::path Resolve(const std::string& reference, const Rendering::MaterialBuildContext& context) const
    {
        return Rendering::ShaderComposer::ResolveShaderReference(reference, MaterialFolder(), context);
    }

    // The program key of `document` as a material in the material folder.
    ProgramKey KeyOf(const MaterialDocument& document, const Rendering::MaterialBuildContext& context) const
    {
        ProgramKey result;
        std::vector<std::string> errors;
        if (!Rendering::ComputeMaterialProgramKey(document, MaterialFolder() / "probe.material", context,
                                                  Rendering::MaterialKeyword::Instanced,
                                                  Rendering::VertexAttributeFlags::None, {}, result.Key, errors))
            result.Key.clear();
        if (!errors.empty())
            result.Error = errors.front();
        return result;
    }

    fs::path m_Staged;
    fs::path m_Root;
    fs::path m_Game;
    MountShape m_Shape = MountShape::Packaged;
    AssetManager m_Assets;
    std::optional<FileSystem::ScopedShippedContent> m_Packed;
};

} // namespace

// The packaged game's shape: no 'editor' source, so the adapter folder is found through the implicit resolve.
TEST_F(MaterialRoadFromPackedContent, AMaterialVariantComposesWhenTheShaderTreeIsOnlyInThePackedFile)
{
    ExpectTheSameRoadFromThePackedFile(MountShape::Packaged);
}

// A Player with its own staged root, and the Editor: the 'editor' source's folder is the adapter folder.
TEST_F(MaterialRoadFromPackedContent, AMaterialVariantComposesWhenTheShaderTreeIsOnlyInThePackedFileWithAStagedEditorSource)
{
    ExpectTheSameRoadFromThePackedFile(MountShape::StagedEditor);
}

// The material system's readiness test passes for the packed arm's context, as for the loose arm's. No Initialize:
// the bare system makes no device.
TEST_F(MaterialRoadFromPackedContent, TheBuildContextIsReadyWhenTheAdapterFolderIsOnlyInThePackedFile)
{
    ASSERT_NO_FATAL_FAILURE(WriteLooseTree(MountShape::Packaged));
    ASSERT_TRUE(IsReady(TakeArm().Context));
    ASSERT_NO_FATAL_FAILURE(MoveShadersIntoThePackedFile());
    ExpectNoShaderFileOnDisk();
    EXPECT_TRUE(IsReady(TakeArm().Context));
}

// The net for a probe that no line above names: each engine surface, and the module's, gives the loose arm's program
// key in the packaged game's shape.
TEST_F(MaterialRoadFromPackedContent, EveryEngineSurfaceGivesTheSameProgramKeyFromThePackedFile)
{
    ASSERT_NO_FATAL_FAILURE(WriteLooseTree(MountShape::Packaged));
    const std::vector<std::string> surfaces = EngineSurfaces();
    ASSERT_GT(surfaces.size(), 1u);
    const std::vector<ProgramKey> loose = KeysOf(surfaces);
    ASSERT_NO_FATAL_FAILURE(MoveShadersIntoThePackedFile());
    ExpectNoShaderFileOnDisk();
    const std::vector<ProgramKey> packed = KeysOf(surfaces);
    for (std::size_t i = 0; i < surfaces.size(); ++i)
    {
        EXPECT_FALSE(loose[i].Key.empty()) << surfaces[i] << ", the loose arm: " << loose[i].Error;
        EXPECT_EQ(packed[i].Key, loose[i].Key) << surfaces[i] << ": " << packed[i].Error;
    }
}

// The Ocean programs, the terrain's height bake and the grass placement hand their shader folder to a compile request
// as `baseDirectory`: the stage under it and its include closure give the loose arm's program key from the packed file.
TEST_F(MaterialRoadFromPackedContent, AProgramUnderItsBaseDirectoryGivesTheSameProgramKeyFromThePackedFile)
{
    ASSERT_NO_FATAL_FAILURE(WriteLooseTree(MountShape::Packaged));
    const ProgramKey loose = OceanProgramKey();
    ASSERT_FALSE(loose.Key.empty()) << loose.Error;
    ASSERT_NO_FATAL_FAILURE(MoveShadersIntoThePackedFile());
    ExpectNoShaderFileOnDisk();
    const ProgramKey packed = OceanProgramKey();
    EXPECT_EQ(packed.Key, loose.Key) << packed.Error;
}

// The export's own pack in place of the hand-written packed file, on the packaged game's shape with the build's stage
// stamp in the engine's tree: the road and the program keys are the loose arm's, and an engine package loads by name.
TEST_F(MaterialRoadFromPackedContent, AnExportedGamesShaderRoadHolds)
{
    ASSERT_NO_FATAL_FAILURE(WriteLooseTree(MountShape::Packaged));
    WriteText(EngineTree() / ".stage-shaders.stamp", "");
    const std::vector<std::uint8_t> stage = {0x03, 0x02, 0x23, 0x07};
    std::string error;
    ASSERT_TRUE(Rendering::SaveShaderPkg(EngineTree() / "probe_engine.shaderpkg", Rendering::ShaderMeta{}, {{"cs", stage}},
                                         std::nullopt, &error))
        << error;
    const Arm loose = TakeArm();
    ASSERT_NO_FATAL_FAILURE(ExportTheGame());
    ExpectNoShaderFileOnDisk();
    ExpectTheSameRoad(loose, TakeArm());
    Rendering::ShaderPackage package;
    ASSERT_TRUE(LoadEnginePackage("Shaders/probe_engine.shaderpkg", package, error)) << error;
    EXPECT_EQ(package.stageBytes["cs"], stage);
}

// A development run over a packed tree (a content folder and a packed file at one folder) takes the modules on disk
// and the modules that only the packed file holds; a module that both hold, in any letter case, is taken once.
TEST(MaterialRoadModuleWalk, AContentFolderAndAPackedFileAtOneFolderGiveTheLooseAndThePackedModules)
{
    const fs::path root = fs::temp_directory_path() /
                          ("ge_module_walk_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path game = root / "Game";
    const fs::path adapter = game / "Assets" / "Shaders";
    WriteText(adapter / "Loose" / "Surfaces" / "loose_probe.glsl", kSurfaceText);
    FileSystem::ContentArchiveWriter writer;
    writer.Add("Assets/Shaders/Packed/Surfaces/packed_probe.glsl", {std::vector<std::uint8_t>{'p'}});
    writer.Add("Assets/Shaders/LOOSE/Surfaces/loose_probe.glsl", {std::vector<std::uint8_t>{'l'}});
    std::string error;
    ASSERT_TRUE(writer.Write(root / "Content.gepak", error)) << error;
    FileSystem::ContentSources sources;
    sources.AddFolder(game);
    ASSERT_TRUE(sources.AddArchive(root / "Content.gepak", game, error)) << error;
    FileSystem::MountContent(std::move(sources));
    std::vector<fs::path> modules;
    AppendStagedModuleShaderDirs(adapter, modules);
    FileSystem::MountContent({});
    EXPECT_EQ(modules.size(), 2u);
    EXPECT_TRUE(Holds(modules, adapter / "Loose"));
    EXPECT_TRUE(Holds(modules, adapter / "Packed"));
    fs::remove_all(root);
}
