// MaterialVariantCook — offline compilation of a project's material shader
// variants into a relocatable shader cache.
//
// A runtime without a shader compiler (wasm) can still bring materials up: it
// composes the same source and addresses the same content-derived cache key, so
// every variant this tool wrote is served straight from the cache. What it
// cannot do is compile a variant nobody cooked — so what is enumerated here is
// exactly what that runtime can draw.
//
//     MaterialVariantCook --project <dir> --engine-shaders <dir> [--cache <dir>]
//                         [--package-shaders <dir>]...
//                         [--scan <dir> [--scan-alias <alias>]]... [--verify]
//                         [--web --shadercook <shadercook.py>]
//                         [--particle-row <variant>] [--jobs <count>]
//                         [--reuse-cache <dir>] [--world-pass-reach <file>]
//                         [--mesh-layouts <file>]
//
// The cache root defaults to <project>/.Cache/Shaders — the location the
// runtime probes — so the cooked tree ships by copying the project.
//
// --scan adds another root's materials. A graph material's generated surface
// is named "<alias>/<path under its root>", which the runtime derives from its
// mount table, so a scan root's alias must be the one the runtime mounts it
// under. A root that a package manifest names as its assets folder takes that
// package's alias, derived as the package resolver derives it; --scan-alias
// names any other root. Aliases are spelled and checked as
// AssetManager::RegisterSource spells and checks them. The --project root is
// "project".
//
// --reuse-cache names a shader cache the editor compiled into. A variant whose
// program it holds, still valid as the runtime validates a cache entry, is
// copied into the cook's cache instead of compiled; the cache is
// content-addressed, so the same key is the same program in any root.
//
// A desktop cook also compiles the engine's compute programs that the runtime
// builds from the engine shader tree through the same compile service (the
// terrain grass placement's), reported on the same "ok" lines, so an export
// ships them with the materials.
//
// Beside the programs, the cook writes the cache's program index
// (ShaderProgramIndex, program-index.bin): each cooked variant's build inputs
// mapped to its program, so the runtime that ships the cache loads a variant's
// program without composing its source or hashing its include closure. Every
// run rewrites it from that run's variants.
//
// --verify re-resolves every cooked variant with the compiler switched off,
// which is the same code path the shipped runtime takes, and checks the program
// index serves every variant. A variant that only resolves with a compiler
// present is a cook that did not actually land.
//
// --web cooks the WebGPU-class profile: the compat shader profile (no
// buffer_device_address, no descriptor indexing — the two things naga refuses
// in the desktop material SPIR-V) plus a "<stage>-wgsl" chunk per variant, so
// a browser that ingests no SPIR-V still gets a pipeline. The compat profile is
// a compile input, so a web cache and a desktop cache address different keys
// and can share a cache root without colliding.
//
// --particle-row cooks only the named row of the particle request set
// (Particles::ParticleRenderVariants) for each particle shape instead of the
// whole set: a check that every shape composes and translates, at a fraction
// of the cost. A cache cooked with it is incomplete for particles; an export
// cooks the whole set.
//
// --jobs bounds how many variants compile at once and, under --web, how many
// WGSL translations run at once; the default is one per hardware thread. The
// report lists the variants in the same order whatever the count, because the
// export reads it.

#include "AssetCore/PathNormalization.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetSourceAlias.h"
#include "Assets/MaterialAsset.h"
#include "Assets/Packages/PackageManifest.h"
#include "Assets/Packages/PackageResolver.h"
#include "Engine/Build/MaterialVariantCookTool.h"
#include "Engine/Rendering/MaterialPrewarmVariants.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialShaderPackageBuilder.h"
#include "Particles/Rendering/ParticleMaterials.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RendererProfile.h"
#include "Rendering/Materials/MaterialBuildContext.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/ShaderCache/ShaderProgramIndex.h"
#include "CBTTerrainECS/CBTTerrainMaterial.h"
#include "EZTreeECS/EZTreeRuntimeMaterials.h"
#include "TerrainGrass/GrassComputePrograms.h"
#include "TerrainGrass/GrassDrawMode.h"
#include "TerrainGrass/GrassMaterialKeywords.h"
#include "Ocean/OceanPlanarReflection.h"
#include "Ocean/OceanSurfaceMaterial.h"
#include "Platform/Process.h"
#include "Types/PathUtils.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/StringUtils.h"
#include "CookWorkers.h"
#include "WebWgslCook.h"
#include "MeshVariantTable.h"
#include "VariantRequests.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

// One shader variant of one material: the pass keywords the renderer will ask
// for, and the vertex layout the mesh feeding it carries.
using GameEngine::Tools::MaterialCook::VariantRequest;
using GameEngine::Tools::MaterialCook::ImportedMeshMaterialTarget;
using GameEngine::Tools::MaterialCook::kDepthMaskRows;
// The table cannot include the engine's headers, so the cook pins its depth rows to the recorder's keywords here.
static_assert(GameEngine::Tools::MaterialCook::kDepth == GameEngine::Engine::Renderer::kEntityDepthPassKeywords,
              "the cook's depth rows must key the heads the entity depth recorder asks for");
using GameEngine::Tools::MaterialCook::kImportedMeshMaterialTargets;
using GameEngine::Tools::MaterialCook::kForwardColor;
using GameEngine::Tools::MaterialCook::kForwardColorIbl;
using GameEngine::Tools::MaterialCook::kMeshVariants;
using GameEngine::Tools::MaterialCook::kPerViewKeywordsWithoutSceneColorGrab;

// A --scan root, the --scan-alias given for it, and the alias its generated
// surfaces are named under once ResolveScanAlias has settled it.
struct ScanRoot
{
    fs::path Path;
    std::optional<std::string> GivenAlias;
    std::string Alias;
};

struct Options
{
    fs::path Project;
    fs::path EngineShaders;
    fs::path Cache;
    std::vector<fs::path> PackageShaders;
    std::vector<ScanRoot> ScanRoots;
    fs::path ShaderCookScript;
    bool Verify = false;
    bool Web = false;
    // How many variants compile, and under --web translate, at once; 0 = one per hardware thread.
    size_t Jobs = 0;
    // The one particle request-set row each particle shape cooks under --particle-row.
    std::optional<VariantRequest> ParticleRow;
    // The world passes the project's content reaches (--world-pass-reach), cooked beside the mesh table's rows.
    std::vector<WorldPassViewReach> WorldPassReach;
    // The file WorldPassReach was read from; the cook record names it.
    fs::path WorldPassReachFile;
    // The (material, vertex layout) pairs the shipped meshes draw (--mesh-layouts): the prewarm warms each pair's
    // material on the pair's layout too. A web cook makes no prewarm rows and so uses none.
    std::vector<MeshLayoutPair> MeshLayoutPairs;
    // The file MeshLayoutPairs was read from; the cook record names it.
    fs::path MeshLayoutsFile;
    // A shader cache whose programs the cook takes instead of compiling them again.
    std::optional<fs::path> ReuseCache;
};

// One material the cook is responsible for. A project's .material assets are
// the obvious members; the engine's built-in default PBR document is the
// non-obvious one — every primitive and every model without an assigned
// material draws with it, so a cache without its variants renders nothing even
// though the project looks fully cooked. A target may carry its own variant
// list (built-in contributor materials request one specific keyword set at
// registration, not the mesh-material table); empty means kMeshVariants. Rows are
// expanded with the optional pass keywords (contact shadows) unless the target
// lists exactly what its pass draws with (`ExpandsOptionalPasses` false).
// `ImportedMeshMaterial` marks the documents an imported model's materials
// compose as (the built-in default PBR family): the only ones a mesh with a
// COLOR_0 stream reaches on a cooked-only runtime, so the only ones that cook
// the vertex-colour rows. `Prewarmed` marks a material the runtime prewarms on
// registration (a project's .material and the imported mesh materials): a
// desktop cook adds every key that prewarm asks for.
struct CookSource
{
    std::string Name;
    fs::path MaterialPath;
    MaterialDocument Document;
    std::vector<VariantRequest> Variants;
    bool ImportedMeshMaterial = false;
    bool ExpandsOptionalPasses = true;
    bool Prewarmed = false;
};

// Preparation precedes variant enumeration because graph tags shape the document.
struct CookTarget
{
    std::string Name;
    fs::path MaterialPath;
    Engine::Renderer::MaterialShaderPackageBuilder Builder;
    std::vector<VariantRequest> Variants;
    bool ImportedMeshMaterial = false;
    bool ExpandsOptionalPasses = true;
    bool Prewarmed = false;
};

// The world passes a cooked material's colour pass is drawn with: those the shipped render graphs draw
// with, as the runtime's prewarm resolves them (RenderServices::ResolveWorldPassKeywordsForPrewarm):
// ForwardPlus.rendergraph's (with IBL), and Web.rendergraph's, which is also what prewarm asks for
// before a graph is applied; and every world pass `rows` declares (its ForwardPlus rows), which adds
// the per-view keywords a volume or view setting turns on (GTAO, SSSR, DDGI, contact shadows). The
// colour pass draws a crossfading tail under any of them (it adds LodCrossfade to the view's
// keywords per segment). `rows` are the declared rows before the relief, grab and material keyword
// expansions, so each ForwardPlus row's keywords are a world pass's.
std::vector<MaterialKeyword> PrewarmedWorldPasses(const std::vector<VariantRequest>& rows)
{
    std::vector<MaterialKeyword> worldPasses = {kForwardColor, kForwardColorIbl};
    for (const VariantRequest& row : rows)
        if (HasKeyword(row.PassKeywords, MaterialKeyword::ForwardPlus) &&
            std::find(worldPasses.begin(), worldPasses.end(), row.PassKeywords) == worldPasses.end())
            worldPasses.push_back(row.PassKeywords);
    return worldPasses;
}

// The world passes the prewarm draws without a camera prepass: the asset preview's, and the planar mirror's of each
// reached state of a world pass whose views can hold an ocean (Ocean::PlanarReflectionWorldPassKeywords). The mirror
// keeps the sky light of the view it reflects, so each sky light twin of the state gives one (SkyLightTwinKeywords).
std::vector<MaterialKeyword> PrewarmedPassesWithoutPrepass(std::span<const WorldPassViewReach> reaches)
{
    std::vector<MaterialKeyword> passes(std::begin(Engine::Renderer::kPrewarmPassesWithoutPrepass),
                                        std::end(Engine::Renderer::kPrewarmPassesWithoutPrepass));
    for (const WorldPassViewReach& reach : reaches)
    {
        if (!reach.PlanarReflectionPass)
            continue;
        for (const WorldPassViewState& state : ReachedWorldPassViewStates(reach))
        {
            const MaterialKeyword declaring = ComposeWorldPassViewKeywords(reach.PassKeywords, state);
            for (const MaterialKeyword declaringWithSkyLight :
                 GameEngine::Tools::MaterialCook::SkyLightTwinKeywords(declaring))
            {
                const MaterialKeyword mirror = Ocean::PlanarReflectionWorldPassKeywords(
                    declaringWithSkyLight, declaring & MaterialKeyword::HeightFog);
                if (std::find(passes.begin(), passes.end(), mirror) == passes.end())
                    passes.push_back(mirror);
            }
        }
    }
    return passes;
}

// The registration key the runtime prewarms `target` from (MaterialSystem::DeriveRegistrationVariantKey):
// the document's own keywords and the vertex modifier's form, on the standard mesh layout. Registration
// gives a graph surface that reads tangents the tangent layout; the build composes the tangent layout
// for such a surface whatever layout it is asked for, so the standard layout names the same programs.
// The relief march is taken from the height-map binding alone; the build narrows it away from a
// surface that does not march.
ShaderVariantKey PrewarmBaseKey(const CookTarget& target, const MaterialBuildContext& context)
{
    const MaterialDocument& document = target.Builder.GetDocument();
    ShaderVariantKey key = Engine::Renderer::DeriveBaseVariantKey(document);
    key.vertexFlags = VertexAttributeFlags::StandardMesh;
    ApplyVertexModifierKeyword(key, document, target.MaterialPath.parent_path(), context);
    const auto heightMap = document.textures.find(kParallaxHeightMapSlot);
    if (heightMap != document.textures.end() && !heightMap->second.empty())
        key.materialKeywords |= MaterialKeyword::Parallax;
    if (document.customVertexShader)
        ApplyCustomVertexShaderClamp(key);
    return key;
}

// Adds each key that the runtime's prewarm of `target` (MaterialPrewarmVariantKeys) asks for under each of
// `worldPasses`, with `passesWithoutPrepass` as its passes drawn without a prepass, that `rows` lacks. A world pass
// with a per-view keyword the transmissive pass draws without gets no scene-color-grab key.
void AddPrewarmVariants(std::vector<VariantRequest>& rows, const CookTarget& target,
                        const MaterialBuildContext& context, const std::vector<MaterialKeyword>& worldPasses,
                        std::span<const MaterialKeyword> passesWithoutPrepass,
                        std::span<const VertexAttributeFlags> meshLayouts)
{
    const MaterialDocument& document = target.Builder.GetDocument();
    // The fixed layouts and the shipped meshes' own. A mesh registers the material on its own layout, so each of
    // those layouts also takes the registration key.
    std::vector<VertexAttributeFlags> layouts(std::begin(Engine::Renderer::kPrewarmMeshLayouts),
                                              std::end(Engine::Renderer::kPrewarmMeshLayouts));
    layouts.insert(layouts.end(), meshLayouts.begin(), meshLayouts.end());
    std::vector<ShaderVariantKey> bases = {PrewarmBaseKey(target, context)};
    for (const VertexAttributeFlags layout : meshLayouts)
    {
        bases.push_back(bases.front());
        bases.back().vertexFlags = layout;
    }
    for (const ShaderVariantKey& base : bases)
    {
        for (const MaterialKeyword worldPass : worldPasses)
        {
            const bool drawnWithoutTheGrab =
                (worldPass & kPerViewKeywordsWithoutSceneColorGrab) != MaterialKeyword::None;
            for (const ShaderVariantKey& key : Engine::Renderer::MaterialPrewarmVariantKeys(
                     base, worldPass, document.customVertexShader, Engine::Renderer::DeriveRenderedAlphaMode(document),
                     document.ignoreVertexColor, layouts, passesWithoutPrepass))
            {
                if (drawnWithoutTheGrab && HasKeyword(key.materialKeywords, MaterialKeyword::SceneColorGrab))
                    continue;
                if (std::any_of(rows.begin(), rows.end(), [&](const VariantRequest& row)
                                { return row.PassKeywords == key.materialKeywords && row.VertexFlags == key.vertexFlags; }))
                    continue;
                char name[32];
                std::snprintf(name, sizeof(name), "prewarm-0x%llx",
                              static_cast<unsigned long long>(key.materialKeywords));
                rows.push_back({name + GameEngine::Tools::MaterialCook::MeshLayoutSuffix(key.vertexFlags),
                                key.materialKeywords, key.vertexFlags});
            }
        }
    }
}

// The material name the export's mesh layout pairs give `target` (MeshLayoutPair::Material): a project material's
// identity key, or ImportedMeshMaterialName for the stand-in of an alpha mode. Empty for any other target.
std::string MeshLayoutMaterialName(const CookTarget& target, const MaterialBuildContext& context)
{
    if (target.ImportedMeshMaterial)
        return ImportedMeshMaterialName(target.Builder.GetDocument().alphaMode);
    if (target.Prewarmed)
        return MaterialSourceIdentityKey(target.MaterialPath, context);
    return {};
}

// The layouts `pairs` name for `target`, sorted, each once.
std::vector<VertexAttributeFlags> TargetMeshLayouts(const CookTarget& target, const MaterialBuildContext& context,
                                                    std::span<const MeshLayoutPair> pairs)
{
    const std::string name = MeshLayoutMaterialName(target, context);
    std::vector<VertexAttributeFlags> layouts;
    if (name.empty())
        return layouts;
    for (const MeshLayoutPair& pair : pairs)
        if (pair.Material == name && std::find(layouts.begin(), layouts.end(), pair.Layout) == layouts.end())
            layouts.push_back(pair.Layout);
    std::sort(layouts.begin(), layouts.end());
    return layouts;
}

// `meshLayouts` are the layouts beyond the table's four that shipped meshes draw `target` with (TargetMeshLayouts):
// the prewarm makes the target's keys on them too, by the run time's own rule. `passesWithoutPrepass` is
// PrewarmedPassesWithoutPrepass of `worldPassReach`.
std::vector<VariantRequest> VariantsFor(const CookTarget& target, const MaterialBuildContext& context, bool web,
                                        std::span<const WorldPassViewReach> worldPassReach,
                                        std::span<const MaterialKeyword> passesWithoutPrepass,
                                        std::span<const VertexAttributeFlags> meshLayouts)
{
    const MaterialDocument& document = target.Builder.GetDocument();
    auto rows = GameEngine::Tools::MaterialCook::SelectVariantRequests(
        kMeshVariants, target.Variants, kDepthMaskRows, document.alphaMode);
    // A target with its own rows draws only those; a mesh material draws in every world pass the project reaches.
    if (target.Variants.empty())
        GameEngine::Tools::MaterialCook::AddReachedWorldPassVariants(rows, worldPassReach);
    if (target.ExpandsOptionalPasses)
        GameEngine::Tools::MaterialCook::ExpandOptionalPassVariants(rows);
    GameEngine::Tools::MaterialCook::ExpandSkyLightVariants(rows);
    const std::vector<MaterialKeyword> worldPasses = PrewarmedWorldPasses(rows);
    const auto heightMap = document.textures.find(kParallaxHeightMapSlot);
    const bool bindsHeightMap =
        target.Variants.empty() && heightMap != document.textures.end() && !heightMap->second.empty();
    GameEngine::Tools::MaterialCook::ExpandParallaxDepthVariants(rows, bindsHeightMap, web);
    const MaterialKeyword materialKeywords = Engine::Renderer::DeriveBaseVariantKey(document).materialKeywords;
    GameEngine::Tools::MaterialCook::ExpandSceneColorGrabVariants(
        rows, HasKeyword(materialKeywords, MaterialKeyword::Transmission));
    GameEngine::Tools::MaterialCook::AddMaterialKeywords(rows, materialKeywords);
    // A web cook keeps its declared rows: a browser's cook translates every row to WGSL.
    if (!web && target.Prewarmed)
        AddPrewarmVariants(rows, target, context, worldPasses, passesWithoutPrepass, meshLayouts);
    // Last, so every colour row gets its vertex-colour twin: the declared rows, the grab and relief rows,
    // and the prewarm's crossfade tails, which a mesh with a COLOR_0 stream draws with it too.
    GameEngine::Tools::MaterialCook::ExpandVertexColorVariants(
        rows, target.ImportedMeshMaterial && !document.ignoreVertexColor);
    return rows;
}

// The alias the runtime mounts a package under when its manifest names `root`
// as the package's assets folder: SanitizePackageAlias of the manifest's name,
// as PackageResolver derives it. Empty when no manifest above `root` names it.
// A package.json that is not an engine package manifest names no root.
std::string ManifestAlias(const fs::path& root)
{
    const fs::path mountRoot = AssetPaths::NormalizeMountRoot(root);
    for (fs::path directory = mountRoot;; directory = directory.parent_path())
    {
        std::error_code ec;
        const fs::path manifestFile = directory / "package.json";
        PackageManifest manifest;
        std::string notAPackageManifest;
        if (fs::is_regular_file(manifestFile, ec) &&
            TryLoadPackageManifest(manifestFile, manifest, notAPackageManifest) &&
            !manifest.AssetsDir.empty() &&
            AssetPaths::NormalizeMountRoot(directory / manifest.AssetsDir) == mountRoot)
            return SanitizePackageAlias(manifest.Name);
        if (directory == directory.parent_path())
            return {};
    }
}

// Settles a scan root's alias, the given one or its package's, in the spelling
// the runtime registers, and refuses one the runtime could not mount.
bool ResolveScanAlias(ScanRoot& scan, std::string& error)
{
    const std::string alias = scan.GivenAlias ? *scan.GivenAlias : ManifestAlias(scan.Path);
    if (!scan.GivenAlias && alias.empty())
    {
        error = "--scan " + PathToUtf8(scan.Path) +
                ": no package manifest names this folder as its package's assets folder, so the "
                "alias the runtime mounts it under is unknown; pass --scan-alias <alias>";
        return false;
    }
    scan.Alias = AssetPathSyntax::NormalizeAssetSourceAlias(alias);
    if (!AssetPathSyntax::IsValidAssetSourceAlias(scan.Alias))
    {
        error = "--scan " + PathToUtf8(scan.Path) + ": the alias '" + alias +
                "' is not a valid source alias; an alias is lower-cased and must be non-empty "
                "and use only letters, digits, '-' and '_'";
        return false;
    }
    return true;
}

// True when the material build can take `path`. The build hands source and package paths on as path::string()
// text, which on Windows is in the system code page and throws for a name that the code page cannot spell.
bool MaterialBuildCanCarry(const fs::path& path)
{
    try
    {
        static_cast<void>(path.string());
        return true;
    }
    catch (const std::system_error&)
    {
        return false;
    }
}

// False, with `error` set, for the first option whose path the material build cannot take. The reach file and
// the mesh layouts file are not among them: the tool reads them itself.
bool CheckMaterialBuildCanCarry(const Options& options, std::string& error)
{
    std::vector<std::pair<std::string_view, const fs::path*>> paths{
        {"--project", &options.Project}, {"--engine-shaders", &options.EngineShaders}, {"--cache", &options.Cache}};
    for (const fs::path& directory : options.PackageShaders)
        paths.emplace_back("--package-shaders", &directory);
    for (const ScanRoot& scan : options.ScanRoots)
        paths.emplace_back("--scan", &scan.Path);
    if (options.ReuseCache)
        paths.emplace_back("--reuse-cache", &*options.ReuseCache);
    for (const auto& [option, path] : paths)
    {
        // A relative path is checked, and named, as the absolute path that the material build is given.
        std::error_code ec;
        const fs::path absolute = fs::absolute(*path, ec);
        const fs::path& checked = ec ? *path : absolute;
        if (MaterialBuildCanCarry(checked))
            continue;
        error = std::string(option) + " " + PathToUtf8(checked) +
                ": the material build cannot read a path with a name that the system code page cannot spell; "
                "move it to a folder whose names use only characters of the code page";
        return false;
    }
    return true;
}

// `args` are UTF-8 on every platform, without the program name, so a path option is read with PathFromUtf8.
bool ParseOptions(const std::vector<std::string>& args, Options& out, std::string& error)
{
    for (std::size_t i = 0; i < args.size(); ++i)
    {
        const std::string& arg = args[i];
        auto value = [&i, &args, &arg, &error](auto& dst) {
            if (i + 1 >= args.size())
            {
                error = arg + " needs a value";
                return false;
            }
            const std::string& text = args[++i];
            if constexpr (std::is_same_v<std::decay_t<decltype(dst)>, fs::path>)
                dst = PathFromUtf8(text);
            else
                dst = text;
            return true;
        };
        if (arg == "--project")
        {
            if (!value(out.Project)) return false;
        }
        else if (arg == "--engine-shaders")
        {
            if (!value(out.EngineShaders)) return false;
        }
        else if (arg == "--cache")
        {
            if (!value(out.Cache)) return false;
        }
        else if (arg == "--package-shaders")
        {
            fs::path p;
            if (!value(p)) return false;
            out.PackageShaders.push_back(std::move(p));
        }
        else if (arg == "--scan")
        {
            ScanRoot scan;
            if (!value(scan.Path)) return false;
            out.ScanRoots.push_back(std::move(scan));
        }
        else if (arg == "--scan-alias")
        {
            if (out.ScanRoots.empty() || out.ScanRoots.back().GivenAlias)
            {
                error = "--scan-alias names the --scan root just before it";
                return false;
            }
            std::string alias;
            if (!value(alias)) return false;
            out.ScanRoots.back().GivenAlias = std::move(alias);
        }
        else if (arg == "--shadercook")
        {
            if (!value(out.ShaderCookScript)) return false;
        }
        else if (arg == "--reuse-cache")
        {
            fs::path cache;
            if (!value(cache)) return false;
            out.ReuseCache = std::move(cache);
        }
        else if (arg == "--verify")
        {
            out.Verify = true;
        }
        else if (arg == "--web")
        {
            out.Web = true;
        }
        else if (arg == "--jobs")
        {
            std::string count;
            if (!value(count)) return false;
            // from_chars takes digits only: no sign, no whitespace, no wrap of "-1".
            size_t parsed = 0;
            const char* last = count.data() + count.size();
            const auto [end, status] = std::from_chars(count.data(), last, parsed);
            if (status != std::errc{} || end != last || parsed == 0)
            {
                error = "--jobs needs a positive whole number (1 or more, digits only), got '" +
                        count + "'";
                return false;
            }
            out.Jobs = parsed;
        }
        else if (arg == "--particle-row")
        {
            std::string name;
            if (!value(name)) return false;
            const auto rows = Particles::ParticleRenderVariants();
            const auto row = std::find_if(rows.begin(), rows.end(),
                                          [&name](const Particles::ParticleRenderVariant& r) { return r.Name == name; });
            if (row == rows.end())
            {
                error = "--particle-row " + name +
                        ": not a row of the particle request set; name one such as 'base' or "
                        "'forward-color'";
                return false;
            }
            out.ParticleRow = VariantRequest{row->Name, row->PassKeywords, row->VertexFlags};
        }
        else if (arg == "--world-pass-reach")
        {
            fs::path file;
            if (!value(file)) return false;
            out.WorldPassReach = ReadWorldPassViewReachFile(file, error);
            out.WorldPassReachFile = file;
            if (!error.empty())
            {
                error = "--world-pass-reach: " + error;
                return false;
            }
        }
        else if (arg == "--mesh-layouts")
        {
            fs::path file;
            if (!value(file)) return false;
            out.MeshLayoutPairs = ReadMeshLayoutPairsFile(file, error);
            out.MeshLayoutsFile = file;
            if (!error.empty())
            {
                error = "--mesh-layouts: " + error;
                return false;
            }
        }
        else
        {
            error = "unknown argument: " + arg;
            return false;
        }
    }

    if (out.Project.empty() || out.EngineShaders.empty())
    {
        error = "--project and --engine-shaders are required";
        return false;
    }
    if (!fs::is_directory(out.Project))
    {
        error = "not a directory: " + PathToUtf8(out.Project);
        return false;
    }
    FlatSet<std::string> aliases;
    aliases.Insert(std::string(kAssetSourceAliasProject));
    for (ScanRoot& scan : out.ScanRoots)
    {
        if (!fs::is_directory(scan.Path))
        {
            error = "not a directory: " + PathToUtf8(scan.Path);
            return false;
        }
        if (!ResolveScanAlias(scan, error))
            return false;
        if (!aliases.Insert(scan.Alias))
        {
            error = "--scan " + PathToUtf8(scan.Path) + ": the alias '" + scan.Alias +
                    "' is already taken (the --project root is 'project'); name this root "
                    "with --scan-alias <alias>, the alias the runtime mounts it under";
            return false;
        }
    }
    if (!fs::is_directory(out.EngineShaders))
    {
        error = "not a directory: " + PathToUtf8(out.EngineShaders);
        return false;
    }
    if (out.Web && out.ShaderCookScript.empty())
    {
        error = "--web needs --shadercook <path to Tools/ShaderCook/shadercook.py>";
        return false;
    }
    if (!out.ShaderCookScript.empty() && !fs::is_regular_file(out.ShaderCookScript))
    {
        error = "not a file: " + PathToUtf8(out.ShaderCookScript);
        return false;
    }
    if (out.ReuseCache && !fs::is_directory(*out.ReuseCache))
    {
        error = "not a directory: " + PathToUtf8(*out.ReuseCache);
        return false;
    }
    if (out.Cache.empty())
        out.Cache = out.Project / ".Cache" / "Shaders";
    if (out.ReuseCache &&
        AssetPaths::NormalizeMountRoot(*out.ReuseCache) == AssetPaths::NormalizeMountRoot(out.Cache))
    {
        error = "--reuse-cache " + PathToUtf8(*out.ReuseCache) +
                ": this is the cook's own cache; name the cache the editor compiled into";
        return false;
    }
    return true;
}

std::vector<fs::path> FindMaterials(const fs::path& project)
{
    std::vector<fs::path> materials;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(project, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec))
    {
        if (ec)
            break;
        // The cache is output, never input.
        if (it->is_directory(ec) && it->path().filename() == ".Cache")
        {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec) && it->path().extension() == ".material")
            materials.push_back(it->path());
    }
    std::sort(materials.begin(), materials.end());
    return materials;
}

// Whether `path` lies under `root`, both spelled as mount roots are.
bool IsUnderRoot(const fs::path& path, const fs::path& root)
{
    const fs::path relative =
        AssetPaths::NormalizeMountRoot(path).lexically_relative(AssetPaths::NormalizeMountRoot(root));
    return !relative.empty() && *relative.begin() != "..";
}

// The project's materials the cook compiles: every .material under --project and the --scan
// roots. Sorted, each once.
std::vector<fs::path> MaterialsToCook(const Options& options)
{
    std::vector<fs::path> materialPaths = FindMaterials(options.Project);
    for (const ScanRoot& scan : options.ScanRoots)
    {
        std::vector<fs::path> extraMaterials = FindMaterials(scan.Path);
        materialPaths.insert(materialPaths.end(), extraMaterials.begin(), extraMaterials.end());
    }
    std::sort(materialPaths.begin(), materialPaths.end());
    materialPaths.erase(std::unique(materialPaths.begin(), materialPaths.end()),
                        materialPaths.end());
    return materialPaths;
}

// The cook row label of the ocean surface registered with `passKeywords`, one of the subsets of
// Ocean::kOceanSurfacePassKeywords: "ocean-forward" plus a suffix per keyword it carries.
std::string OceanForwardVariantLabel(MaterialKeyword passKeywords)
{
    static_assert(Ocean::kOceanSurfacePassKeywords == (MaterialKeyword::HeightFog |
                                                       MaterialKeyword::SSSRNormalRoughness |
                                                       MaterialKeyword::SkyLightSphere |
                                                       MaterialKeyword::SkyLightFlatHeight),
                  "name every ocean surface pass keyword in its cook label");
    std::string label = "ocean-forward";
    if (HasKeyword(passKeywords, MaterialKeyword::HeightFog))
        label += "-fog";
    if (HasKeyword(passKeywords, MaterialKeyword::SSSRNormalRoughness))
        label += "-reflections";
    if (HasKeyword(passKeywords, MaterialKeyword::SkyLightSphere))
        label += "-sphere";
    if (HasKeyword(passKeywords, MaterialKeyword::SkyLightFlatHeight))
        label += "-flat-height";
    return label;
}

// Every material the project can draw with: `materialPaths`, plus the engine's
// built-in default PBR document, whose stand-in path is anchored under the
// cache root exactly as the runtime anchors it — a directory holding no
// shaders, so it can never shadow the project/package/engine resolution chain.
// Preparation materializes graph surfaces and extends the shared include roots.
// A material that does not load or prepare is one failure in `outFailures` and is not compiled.
std::vector<CookTarget> CollectTargets(const std::vector<fs::path>& materialPaths,
                                       MaterialBuildContext& context, bool web,
                                       const std::optional<VariantRequest>& particleRow,
                                       std::vector<MaterialCookFailure>& outFailures)
{
    const fs::path& cacheRoot = context.CacheRoot;
    std::vector<CookSource> targets;
    for (const fs::path& materialPath : materialPaths)
    {
        MaterialAsset asset(GUID::Generate(), materialPath);
        if (!asset.Load())
        {
            const std::vector<std::string>& errors = asset.GetErrors();
            outFailures.push_back({PathToUtf8(materialPath), {},
                                   errors.empty() ? std::string("the file could not be read") : Join(errors, "; ")});
            continue;
        }
        targets.push_back({PathToUtf8(materialPath.stem()), materialPath, asset.GetDocument(), {}, false, true, true});
    }
    // The standard-PBR stand-ins for imported mesh materials, one per alpha mode
    // (kImportedMeshMaterialTargets); VariantsFor appends the depth-mask rows to
    // the Mask one.
    for (const ImportedMeshMaterialTarget& imported : kImportedMeshMaterialTargets)
    {
        MaterialDocument document = MaterialDocument::CreateDefaultPBR(imported.DocumentName);
        document.alphaMode = imported.AlphaMode;
        targets.push_back({ImportedMeshMaterialName(imported.AlphaMode), cacheRoot / "Synthetic" / imported.File,
                           std::move(document),
                           std::vector<VariantRequest>(imported.Rows.begin(), imported.Rows.end()), true, true,
                           true});
    }

    // Unlit textured placeholder (Polyhaven thumbnail billboards and any other
    // CreateUnlitTextured consumer): registered at runtime per asset, but every
    // instance composes the same source, so one target serves them all.
    targets.push_back({"unlit-textured-placeholder",
                       cacheRoot / "Synthetic" / "unlit_textured.material",
                       MaterialDocument::CreateUnlitTextured("UnlitTextured"), {}});

    // Particle emitters register their materials at runtime from synthetic
    // documents too, and a cooked-only runtime cannot compile the miss. The
    // shapes come from the builder extraction uses, so the composed source (and
    // therefore the variant key) cannot drift; an emitter's values, textures and
    // source material change no program, so one target per shape serves them all.
    // Each shape cooks the particle renderer's own request set, exactly: the
    // late transparent pass draws no optional pass keyword.
    {
        const std::vector<MaterialDocument> shapes = Particles::ParticleRenderMaterialShapes();
        std::vector<VariantRequest> rows;
        if (particleRow)
            rows.push_back(*particleRow);
        else
            for (const Particles::ParticleRenderVariant& variant : Particles::ParticleRenderVariants())
                rows.push_back({variant.Name, variant.PassKeywords, variant.VertexFlags});
        for (size_t index = 0; index < shapes.size(); ++index)
        {
            const std::string name = "particles-" + std::to_string(index);
            targets.push_back({name, cacheRoot / "Synthetic" / (name + ".material"), shapes[index], rows, false, false});
        }
    }

    // The ocean surface registers at runtime from a synthetic document (no
    // .material asset), once per subset of the pass keywords it compiles in
    // (Ocean::kOceanSurfacePassKeywords, the runtime counterpart being
    // Ocean::OceanSurfaceMaterialGuid), so it cooks one row per subset: the
    // registration pipelines are the only variants the renderer requests.
    // The document, the keywords and the subsets come from the Ocean module so
    // the cook and the runtime cannot drift. The compatibility profile draws the
    // surface without any of them.
    {
        CookSource ocean{"ocean-surface", cacheRoot / "Synthetic" / "ocean_surface.material",
                         Ocean::BuildOceanSurfaceMaterialDocument(), {}};
        const MaterialKeyword base = Ocean::OceanSurfaceMaterialKeywords(web);
        const std::size_t setCount = web ? 1u : Ocean::kOceanSurfacePassKeywordSetCount;
        for (std::size_t index = 0u; index < setCount; ++index)
        {
            const MaterialKeyword passKeywords = Ocean::OceanSurfacePassKeywordSet(index);
            // A pass takes at most one sky light keyword (ImageBasedLightingFeature::DecideSkyLightPassKeyword).
            if (HasKeyword(passKeywords, MaterialKeyword::SkyLightSphere) &&
                HasKeyword(passKeywords, MaterialKeyword::SkyLightFlatHeight))
                continue;
            ocean.Variants.push_back(
                {OceanForwardVariantLabel(passKeywords), base | passKeywords, VertexAttributeFlags::None});
        }
        targets.push_back(std::move(ocean));
    }

    // CBT terrain, same shape as the ocean: a synthetic document registered at runtime,
    // taken from the module so the cook and the feature cannot drift. It cannot use the
    // default variant table — customVertexShader forces vertexFlags = None, so every row
    // is one variant rather than four vertex buckets, and the material is not Instanced.
    // The pass re-keys apply here exactly as they do to world geometry: an AO or SSR
    // volume flips the whole colour pass to a keyword set, and a terrain with no cooked
    // row for it disappears rather than degrades.
    {
        using CBTTerrainECS::BuildCBTTerrainMaterialDocument;
        using CBTTerrainECS::CBTTerrainMaterialKeywords;
        const MaterialKeyword base = CBTTerrainMaterialKeywords();
        CookSource terrain{"cbt-terrain", cacheRoot / "Synthetic" / "cbt_terrain.material",
                           BuildCBTTerrainMaterialDocument(), {}};
        terrain.Variants.push_back({"cbt-forward", base, VertexAttributeFlags::None});
        terrain.Variants.push_back({"cbt-forward-sssr",
                                    base | MaterialKeyword::SSSRNormalRoughness,
                                    VertexAttributeFlags::None});
        terrain.Variants.push_back({"cbt-forward-gtao", base | MaterialKeyword::GTAO,
                                    VertexAttributeFlags::None});
        terrain.Variants.push_back({"cbt-forward-gtao-sssr",
                                    base | MaterialKeyword::GTAO |
                                        MaterialKeyword::SSSRNormalRoughness,
                                    VertexAttributeFlags::None});
        // A DDGIVolume resolved for the view re-keys the colour pass exactly like AO
        // or SSR do (this block's own comment above), so DDGI crosses every row above
        // it the same way GTAO and SSSR already cross each other: on its own, and
        // combined with each of the other two. Missed here, a terrain under a DDGI
        // volume has no cooked row and disappears on a cooked-only runtime — the
        // black-screen report this table exists to prevent, just for a keyword this
        // table had not been extended to yet.
        terrain.Variants.push_back({"cbt-forward-ddgi", base | MaterialKeyword::DDGI,
                                    VertexAttributeFlags::None});
        terrain.Variants.push_back({"cbt-forward-ddgi-sssr",
                                    base | MaterialKeyword::DDGI |
                                        MaterialKeyword::SSSRNormalRoughness,
                                    VertexAttributeFlags::None});
        terrain.Variants.push_back({"cbt-forward-ddgi-gtao",
                                    base | MaterialKeyword::DDGI | MaterialKeyword::GTAO,
                                    VertexAttributeFlags::None});
        terrain.Variants.push_back({"cbt-forward-ddgi-gtao-sssr",
                                    base | MaterialKeyword::DDGI | MaterialKeyword::GTAO |
                                        MaterialKeyword::SSSRNormalRoughness,
                                    VertexAttributeFlags::None});
        // The height fog re-keys the colour pass the same way: on its own, and with an AO volume
        // (kAmbientOcclusionAndHeightFogView).
        terrain.Variants.push_back({"cbt-forward-fog", base | MaterialKeyword::HeightFog,
                                    VertexAttributeFlags::None});
        terrain.Variants.push_back(
            {"cbt-forward-gtao-fog",
             Rendering::ComposeWorldPassViewKeywords(base, GameEngine::Tools::MaterialCook::kAmbientOcclusionAndHeightFogView),
             VertexAttributeFlags::None});
        targets.push_back(std::move(terrain));
    }

    // Terrain grass, same shape as the terrain above: a synthetic document taken from the module
    // so cook and feature cannot drift. vertexFlags = None, matching what the feature actually
    // submits — the blade card is a bare two-float buffer the vertex modifier expands, not a
    // standard mesh layout, so none of the StandardMesh buckets describe it.
    //
    // Every profile: a browser ships no compiler, and a desktop game that ships this cache serves
    // the material's registration compile, made on the frame that first draws grass, from it.
    {
        using TerrainGrass::GrassDrawMode;
        // The per-mode document TerrainGrassRenderFeature registers, mirrored here because that
        // builder is private to the feature TU. Only the fields the cook keys on are reproduced.
        const auto grassDocFor = [](GrassDrawMode mode) {
            MaterialDocument doc{};
            doc.lightingModel = "StandardPBR";
            doc.surfaceShader = "TerrainGrass/terrain_grass_surface.glsl";
            doc.vertexModifier = "TerrainGrass/terrain_grass_vertex_modifier.glsl";
            doc.doubleSided = true;
            doc.properties["roughness"] = 0.9f;
            switch (mode)
            {
            case GrassDrawMode::Blend:
                doc.materialName = "Terrain/Grass";
                doc.alphaMode = MaterialAlphaMode::Blend;
                break;
            case GrassDrawMode::Opaque:
                doc.materialName = "Terrain/GrassOpaque";
                doc.alphaMode = MaterialAlphaMode::Opaque;
                doc.keywords = {"GRASS_OPAQUE"};
                break;
            case GrassDrawMode::Dither:
                doc.materialName = "Terrain/GrassDither";
                doc.alphaMode = MaterialAlphaMode::Opaque;
                doc.keywords = {"GRASS_DITHER"};
                break;
            case GrassDrawMode::DitherA2C:
                doc.materialName = "Terrain/GrassA2C";
                doc.alphaMode = MaterialAlphaMode::Opaque;
                doc.keywords = {"GRASS_A2C"};
                break;
            }
            return doc;
        };
        // The feature submits the blade draw with HasVertexMod already set, and
        // MaterialBuildService adds HasVertexOutputMod on top (the modifier
        // declares the output capability). The cook must request the same pair or
        // its rows key on a different define set — HAS_VERTEX_MODIFIER missing —
        // and the cooked-only runtime resolves nothing for the draw.
        const MaterialKeyword base =
            TerrainGrass::kGrassMaterialKeywords | MaterialKeyword::HasVertexMod;
        // None resolves to StandardMesh inside the build (MaterialBuildService),
        // which is what the blade draw asks for.
        const VertexAttributeFlags bladeFlags = VertexAttributeFlags::None;
        // All three draw-mode materials: the feature picks one per view at runtime
        // (authored Blend vs Dither, and Dither splits on the view's sample count),
        // so a cooked-only runtime needs every mode it could resolve to.
        struct GrassModeTarget
        {
            GrassDrawMode Mode;
            const char* TargetName;
            const char* FileName;
        };
        constexpr GrassModeTarget kGrassModes[] = {
            {GrassDrawMode::Blend, "terrain-grass", "terrain_grass.material"},
            {GrassDrawMode::Opaque, "terrain-grass-opaque", "terrain_grass_opaque.material"},
            {GrassDrawMode::Dither, "terrain-grass-dither",
             "terrain_grass_dither.material"},
            {GrassDrawMode::DitherA2C, "terrain-grass-a2c",
             "terrain_grass_a2c.material"},
        };
        for (const GrassModeTarget& gm : kGrassModes)
        {
            CookSource grass{gm.TargetName, cacheRoot / "Synthetic" / gm.FileName,
                             grassDocFor(gm.Mode), {}};
            grass.Variants.push_back({"grass-base", MaterialKeyword::None, bladeFlags});
            grass.Variants.push_back({"grass-forward", base, bladeFlags});
            grass.Variants.push_back({"grass-forward-sssr",
                                      base | MaterialKeyword::SSSRNormalRoughness, bladeFlags});
            grass.Variants.push_back(
                {"grass-forward-gtao", base | MaterialKeyword::GTAO, bladeFlags});
            grass.Variants.push_back({"grass-forward-gtao-sssr",
                                      base | MaterialKeyword::GTAO |
                                          MaterialKeyword::SSSRNormalRoughness,
                                      bladeFlags});
            // WorldRenderNode applies DDGI to every material in the view,
            // including each grass draw mode. Cook its combinations with AO
            // and reflections so a compiler-less runtime can resolve them.
            grass.Variants.push_back(
                {"grass-forward-ddgi", base | MaterialKeyword::DDGI, bladeFlags});
            grass.Variants.push_back({"grass-forward-ddgi-sssr",
                                      base | MaterialKeyword::DDGI |
                                          MaterialKeyword::SSSRNormalRoughness,
                                      bladeFlags});
            grass.Variants.push_back({"grass-forward-ddgi-gtao",
                                      base | MaterialKeyword::DDGI | MaterialKeyword::GTAO,
                                      bladeFlags});
            grass.Variants.push_back({"grass-forward-ddgi-gtao-sssr",
                                      base | MaterialKeyword::DDGI | MaterialKeyword::GTAO |
                                          MaterialKeyword::SSSRNormalRoughness,
                                      bladeFlags});
            grass.Variants.push_back(
                {"grass-forward-fog", base | MaterialKeyword::HeightFog, bladeFlags});
            targets.push_back(std::move(grass));
        }
    }

    if (web)
    {
        // Tree Generator runtime materials: extraction always attaches
        // ez_tree_wind (even when wind is off — the shader early-outs) and
        // leaves always use Mask + ez_tree_leaves.glsl. Scanning the package
        // .material files cooks a different intern identity (no modifier,
        // standard_pbr leaves), so the canopy, bark textures, and wind all
        // miss on a compiler-less runtime. Same builders the extractor uses.
        {
            using EZTreeECS::MakeBarkRuntimeMaterialShape;
            using EZTreeECS::MakeLeafRuntimeMaterialShape;
            using EZTreeECS::MakeTrellisRuntimeMaterialShape;
            targets.push_back({"eztree-bark", cacheRoot / "Synthetic" / "eztree_bark.material",
                               MakeBarkRuntimeMaterialShape(), {}});
            targets.push_back({"eztree-leaves", cacheRoot / "Synthetic" / "eztree_leaves.material",
                               MakeLeafRuntimeMaterialShape(), {}});
            targets.push_back({"eztree-trellis", cacheRoot / "Synthetic" / "eztree_trellis.material",
                               MakeTrellisRuntimeMaterialShape(), {}});
        }
    }
    std::vector<CookTarget> preparedTargets;
    preparedTargets.reserve(targets.size());
    for (CookSource& source : targets)
    {
        Engine::Renderer::MaterialShaderPackageBuilder builder(
            std::move(source.Document), source.MaterialPath, source.Name, context);
        if (!builder.IsPrepared())
        {
            outFailures.push_back({PathToUtf8(source.MaterialPath), {}, Join(builder.GetErrors(), "; ")});
            continue;
        }
        preparedTargets.push_back({std::move(source.Name), std::move(source.MaterialPath),
                                   std::move(builder), std::move(source.Variants), source.ImportedMeshMaterial,
                                   source.ExpandsOptionalPasses, source.Prewarmed});
    }
    return preparedTargets;
}

// One engine compute program the cook compiles beside the materials: a program the runtime builds
// through the shader compile service from the engine shader tree rather than loading prebuilt.
struct ComputeProgramRow
{
    std::string Target;
    std::string Variant;
    ShaderProgramCompileRequest Request;
};

// The desktop runtime's compute programs, built from the engine shader tree `engineShaders` exactly as
// the runtime builds them: the terrain grass placement's (MakeGrassComputeCompileRequest, the full
// profile). Empty when the tree holds no grass sources. A web cook lists none: the browser loads the
// placement's WGSL that Tools/Web/builtin_shader_cook.py cooks.
std::vector<ComputeProgramRow> ComputeProgramRows(const fs::path& engineShaders, bool web)
{
    std::vector<ComputeProgramRow> rows;
    std::error_code ec;
    if (web || !fs::is_regular_file(engineShaders / "TerrainGrass" / TerrainGrass::kGrassPlaceProgram.ShaderFile, ec))
        return rows;
    for (const TerrainGrass::GrassComputeProgram& program : TerrainGrass::kGrassComputePrograms)
        rows.push_back({"terrain-grass-compute", program.ShaderFile,
                        TerrainGrass::MakeGrassComputeCompileRequest(engineShaders, program, false)});
    return rows;
}

// Resolves `row` into the cache roots `context` names: compiled into its cache root, or served from a
// read-only root. Returns the package path, or empty with `error` set.
std::string BuildComputeProgram(const ComputeProgramRow& row, const MaterialBuildContext& context,
                                std::string& error)
{
    ShaderProgramCompileRequest request = row.Request;
    request.readOnlyCacheRoots = context.ReadOnlyCacheRoots;
    request.cacheRoot = context.CacheRoot;
    ShaderProgramCompileResult result{};
    if (!ShaderCompileService::CompileProgramToCache(request, ShaderSourceKind::SpirV, result, &error))
        return {};
    return result.shaderPkgPath.string();
}

constexpr size_t kNoWgslRequest = static_cast<size_t>(-1);

// One variant's result, reported after every WGSL translation has run.
struct VariantOutcome
{
    std::string Label;
    std::string PackagePath;
    std::vector<std::string> BuildErrors;
    bool Built = false;
    // The translation this variant's package needs, or kNoWgslRequest.
    size_t WgslRequest = kNoWgslRequest;
    // Another variant of this run owns the translation of the same package.
    bool SharesTranslation = false;
};

// The logger's drain thread shares the console and writes a message and its
// newline separately, so a result line written in pieces can be split by a log
// line. Each result line, with its indented detail lines, is composed first
// and written with one insertion.
std::string ResultLines(std::string head, const std::vector<std::string>& details)
{
    head += '\n';
    for (const std::string& detail : details)
        head += "        " + detail + '\n';
    return head;
}

// One variant of one prepared target, in the order the cook reports it.
struct CookRow
{
    const CookTarget* Target = nullptr;
    VariantRequest Variant;
};

// What building a row produced that the report and the WGSL translation read. The compiled
// package itself stays on disk; a row keeps the composed source only for the web translation.
struct RowBuild
{
    bool Success = false;
    std::vector<std::string> Errors;
    std::string PackagePath;
    // The key the program index addresses this row's program by (MaterialBuildResult::programIndexKey).
    uint64_t ProgramIndexKey = 0;
    // The device shader inputs this row's program reads (MaterialBuildResult::programIndexDeviceInputs).
    DeviceShaderInputMask ProgramIndexDeviceInputs = 0;
    // The files the build read (MaterialBuildResult::includeClosurePaths): the index records them.
    std::vector<std::string> SourcePaths;
    std::string VertexSource;
    std::string FragmentSource;
    std::vector<std::string> Defines;
    std::vector<fs::path> IncludeRoots;
};

// `pairVariants` gets the count of rows that `meshLayoutPairs` add: each paired target's rows less its rows
// without its layouts.
std::vector<CookRow> CookRows(const std::vector<CookTarget>& targets, const MaterialBuildContext& context,
                              bool web, std::span<const WorldPassViewReach> worldPassReach,
                              std::span<const MeshLayoutPair> meshLayoutPairs, size_t& pairVariants)
{
    std::vector<CookRow> rows;
    pairVariants = 0;
    const std::vector<MaterialKeyword> passesWithoutPrepass = PrewarmedPassesWithoutPrepass(worldPassReach);
    for (const CookTarget& target : targets)
    {
        const std::vector<VertexAttributeFlags> layouts = TargetMeshLayouts(target, context, meshLayoutPairs);
        std::vector<VariantRequest> variants =
            VariantsFor(target, context, web, worldPassReach, passesWithoutPrepass, layouts);
        if (!layouts.empty())
            pairVariants +=
                variants.size() - VariantsFor(target, context, web, worldPassReach, passesWithoutPrepass, {}).size();
        for (VariantRequest& variant : variants)
            rows.push_back({&target, std::move(variant)});
    }
    return rows;
}

// The materials of `pairs` that no target has (MeshLayoutMaterialName), sorted, each once. The export and the cook
// name such a material differently, so its draws on those layouts compile at run time.
std::vector<std::string> UnmatchedMeshLayoutMaterials(const std::vector<CookTarget>& targets,
                                                      const MaterialBuildContext& context,
                                                      std::span<const MeshLayoutPair> pairs)
{
    std::vector<std::string> names;
    for (const CookTarget& target : targets)
        names.push_back(MeshLayoutMaterialName(target, context));
    std::ranges::sort(names);
    std::vector<std::string> unmatched;
    for (const MeshLayoutPair& pair : pairs)
        if (!std::ranges::binary_search(names, pair.Material))
            unmatched.push_back(pair.Material);
    std::ranges::sort(unmatched);
    unmatched.erase(std::unique(unmatched.begin(), unmatched.end()), unmatched.end());
    return unmatched;
}

// One warning for the pairs whose material no target has: their count and the first names.
void WarnUnmatchedMeshLayoutMaterials(const std::vector<std::string>& unmatched)
{
    if (unmatched.empty())
        return;
    constexpr size_t kNamesShown = 3;
    std::string names;
    for (size_t i = 0; i < std::min(unmatched.size(), kNamesShown); ++i)
        names += (i == 0 ? "" : ", ") + unmatched[i];
    if (unmatched.size() > kNamesShown)
        names += ", ...";
    std::cerr << "MaterialVariantCook: warning: " << unmatched.size()
              << " material(s) of the mesh layout pairs match no material of this cook, so their draws on those "
                 "layouts compile at run time: "
              << names << "\n";
}

RowBuild BuildRow(const CookRow& row, bool web)
{
    MaterialBuildResult result = row.Target->Builder.Build(
        ShaderSourceKind::SpirV, row.Variant.PassKeywords, row.Variant.VertexFlags);
    RowBuild build{result.success, std::move(result.errors), std::move(result.generatedShaderPkgPath),
                   result.programIndexKey, result.programIndexDeviceInputs, std::move(result.includeClosurePaths)};
    if (web)
    {
        build.VertexSource = std::move(result.composedVertexSource);
        build.FragmentSource = std::move(result.composedFragmentSource);
        build.Defines = std::move(result.composedDefines);
        build.IncludeRoots = std::move(result.composedIncludeRoots);
    }
    return build;
}

// Builds every row, `jobs` at a time. A build only reads its prepared target and the build
// context, and the compile service stages each package it writes under its own temporary name
// (SaveShaderPkg), so rows that share a content key may compile concurrently.
std::vector<RowBuild> BuildRows(const std::vector<CookRow>& rows, size_t jobs, bool web)
{
    std::vector<RowBuild> builds(rows.size());
    Tools::RunOnCookWorkers(rows.size(), jobs,
                            [&](size_t index) { builds[index] = BuildRow(rows[index], web); });
    return builds;
}

// The message of `ec` as UTF-8. On Windows the C++ runtime writes it in the active code page, and a
// path built from a narrow string reads that code page, so the path converts it through the wide form.
std::string SystemMessageToUtf8(const std::error_code& ec)
{
    const std::u8string utf8 = fs::path(ec.message()).u8string();
    return std::string(utf8.begin(), utf8.end());
}

// Copies the program at `packagePath`, which lies under `fromCache`, to the same key directory
// under `toCache`, and names the copy in `packagePath`. Returns false with `error` naming the
// program when it cannot be copied.
bool CopyIntoCache(std::string& packagePath, const fs::path& fromCache, const fs::path& toCache,
                   std::string& error)
{
    const fs::path relative = AssetPaths::NormalizeMountRoot(packagePath)
                                  .lexically_relative(AssetPaths::NormalizeMountRoot(fromCache));
    const fs::path destination = toCache / relative;
    std::error_code ec;
    fs::create_directories(destination.parent_path(), ec);
    if (!ec)
        fs::copy_file(packagePath, destination, fs::copy_options::overwrite_existing, ec);
    if (ec)
    {
        error = "could not copy the reused program " + PathToUtf8(fs::path(packagePath)) + " to " +
                PathToUtf8(destination) + ": " + SystemMessageToUtf8(ec);
        return false;
    }
    packagePath = destination.string();
    return true;
}

// The program index entry of a built row: its input key and its package's path under `cache`.
// Empty when the package does not lie under the cache (it was not copied in).
std::optional<ShaderProgramIndex::Entry> ProgramIndexEntry(const RowBuild& build, const std::string& packagePath,
                                                           const fs::path& cache)
{
    if (build.ProgramIndexKey == 0 || !IsUnderRoot(packagePath, cache))
        return std::nullopt;
    const fs::path relative =
        AssetPaths::NormalizeMountRoot(packagePath).lexically_relative(AssetPaths::NormalizeMountRoot(cache));
    return ShaderProgramIndex::Entry{build.ProgramIndexKey, relative.generic_string(), build.ProgramIndexDeviceInputs};
}

// The summary of the devices the program index serves: those that compile for its compile inputs and have the device
// shader inputs the cook's device had. A device without one of those inputs compiles the variants that read it at
// first use: the line counts them for each input.
std::string ProgramIndexServedDevicesLine(const std::vector<ShaderProgramIndex::Entry>& entries)
{
    const DeviceShaderInputMask cooked = AvailableDeviceShaderInputs();
    std::string line =
        "the program index serves devices that compile for '" + ShaderProgramIndex::CurrentCompileInputs() + "'";
    if (cooked == 0)
        return line;
    line += " with " + DeviceShaderInputNames(cooked) +
            "; a device without one of them compiles the variants that read it at first use, once on each machine:";
    std::string separator = " ";
    for (const DeviceShaderInput& input : kDeviceShaderInputs)
    {
        if ((cooked & input.Bit) == 0)
            continue;
        size_t reading = 0;
        for (const ShaderProgramIndex::Entry& entry : entries)
            reading += (entry.DeviceInputs & input.Bit) != 0 ? 1 : 0;
        line += separator + std::string(input.Capability) + " " + std::to_string(reading) + " of " +
                std::to_string(entries.size());
        separator = ", ";
    }
    return line;
}

// Checks the written index the way the runtime reads it: loaded for this cook's compile inputs,
// every entry found under its key and naming its row's package. Returns the rows it does not serve.
std::vector<std::string> UnservedByProgramIndex(const fs::path& indexPath,
                                                const std::vector<ShaderProgramIndex::Entry>& entries,
                                                const MaterialBuildContext& context)
{
    std::string reason;
    const std::shared_ptr<const ShaderProgramIndex> index = ShaderProgramIndex::Load(indexPath, context, &reason);
    if (!index)
        return {reason};
    std::vector<std::string> unserved;
    for (const ShaderProgramIndex::Entry& entry : entries)
        if (AssetPaths::NormalizeMountRoot(index->Find(entry.InputKey)) !=
            AssetPaths::NormalizeMountRoot(index->CacheRoot() / entry.PackagePath))
            unserved.push_back(entry.PackagePath);
    return unserved;
}

void PrintUsage(std::ostream& out)
{
    out << "usage: MaterialVariantCook --project <dir> --engine-shaders <dir>\n"
           "                           [--cache <dir>] [--package-shaders <dir>]...\n"
           "                           [--scan <dir> [--scan-alias <alias>]]...\n"
           "                           [--verify] [--web --shadercook <path>]\n"
           "                           [--particle-row <variant>] [--jobs <count>]\n"
           "                           [--reuse-cache <dir>] [--world-pass-reach <file>]\n"
           "                           [--mesh-layouts <file>]\n"
           "--world-pass-reach names the export's list of the world passes the\n"
           "project reaches; each mesh material also cooks the rows of those passes.\n"
           "--mesh-layouts names the export's list of (material, vertex layout) pairs\n"
           "the shipped meshes draw; a desktop cook warms each material on its layouts.\n"
           "--jobs bounds how many variants compile, and under --web how many WGSL\n"
           "translations run, at once (default: one per hardware thread).\n"
           "--scan-alias names the --scan root before it in generated graph surface\n"
           "names and must be the alias the runtime mounts that root under. Without\n"
           "it, a root that a package manifest names as its assets folder takes that\n"
           "package's alias; any other root needs --scan-alias. An alias is\n"
           "lower-cased and uses letters, digits, '-' and '_'. The --project root\n"
           "is 'project'.\n";
}

// `args` are UTF-8, without the program name.
int RunCook(const std::vector<std::string>& args)
{
    Logger::Log::Initialize(Logger::Log::Config{});

    Options options{};
    std::string error;
    if (args.size() == 1 && args[0] == "--help")
    {
        Logger::Log::Shutdown();
        PrintUsage(std::cout);
        return 0;
    }
    if (!ParseOptions(args, options, error))
    {
        Logger::Log::Shutdown();
        std::cerr << "MaterialVariantCook: " << error << "\n";
        PrintUsage(std::cerr);
        return 2;
    }
    // The arguments are well formed, so the refusal is the last line, with no usage text after it.
    if (!CheckMaterialBuildCanCarry(options, error))
    {
        Logger::Log::Shutdown();
        std::cerr << "MaterialVariantCook: " << error << "\n";
        return 2;
    }
    if (!ShaderCompileService::IsCompilerAvailable())
    {
        Logger::Log::Shutdown();
        std::cerr << "MaterialVariantCook: this build has no shader compiler; nothing can be "
                     "cooked. Build the tool from a desktop configuration with shaderc.\n";
        return 2;
    }

    MaterialBuildContext context{};
    context.AdapterShaderDir = fs::absolute(options.EngineShaders);
    context.ProjectRoots = {fs::absolute(options.Project)};
    std::vector<MaterialCookScanRoot> scanRoots;
    for (const ScanRoot& scan : options.ScanRoots)
        scanRoots.push_back({scan.Path, scan.Alias});
    context.AssetSourceRoots = MaterialCookAssetSourceRoots(options.Project, scanRoots);
    context.PackageShaderDirs = options.PackageShaders;
    // A project's own Shaders/ dir is a package shader root like any other.
    const fs::path projectShaders = fs::absolute(options.Project) / "Shaders";
    if (fs::is_directory(projectShaders))
        context.PackageShaderDirs.push_back(projectShaders);
    context.CacheRoot = fs::absolute(options.Cache);
    // Probed before the cook's own cache, with the runtime's validation of a cached program.
    if (options.ReuseCache)
        context.ReadOnlyCacheRoots = {fs::absolute(*options.ReuseCache)};

    // The served device class's compile inputs, from the runtime's FromCapabilities: a desktop has bindless resources,
    // the interpolation functions, clip distances and fragment quad operations (a Vulkan device without maximal
    // reconvergence lacks the last, and compiles the programs that read it at first use); a browser has none of them.
    Rendering::RenderingDeviceCapabilities servedDevice{};
    servedDevice.supportsBindlessResources = !options.Web;
    servedDevice.supportsInterpolationFunctions = !options.Web;
    servedDevice.supportsShaderClipDistance = !options.Web;
    servedDevice.supportsFragmentQuadOperations = !options.Web;
    Rendering::ApplyShaderCompileProfile(Rendering::RendererProfile::FromCapabilities(servedDevice));
    // The SPIR-V target is a compile input too, and a device publishes its own at init
    // (ShaderCompileService::SetMaxSupportedSpirv): 1.6 on Metal and on a Vulkan 1.3 device, which a
    // desktop cook serves. A browser device publishes none, so a web cook keys at the default 1.5.
    // A Vulkan 1.2 device asks for 1.5 and compiles its programs at first use.
    if (!options.Web)
        ShaderCompileService::SetMaxSupportedSpirv(ShaderCompileService::SpirvTarget::Spirv_1_6);

    size_t failed = 0;
    MaterialCookRecord record;
    record.WorldPassReach = options.WorldPassReachFile;
    record.MeshLayouts = options.MeshLayoutsFile;
    const std::vector<CookTarget> targets =
        CollectTargets(MaterialsToCook(options), context, options.Web,
                       options.ParticleRow, record.Failures);
    for (const MaterialCookFailure& failure : record.Failures)
    {
        std::cerr << ResultLines("  FAIL " + failure.Material, {failure.Reason});
        ++failed;
    }

    // Outside the cache root: the cache ships with the content, and the WGSL
    // chain's intermediates are debugging material, not shipped artifacts. Each
    // translation writes under its own <pid>-<index> directory, so concurrent
    // translations, and concurrent cooks on one machine, never share a file. A
    // failure keeps its directory and names the scratch file it wrote.
    const fs::path wgslScratch = fs::temp_directory_path() / "MaterialVariantCookWeb";
    const std::string processTag = std::to_string(Platform::GetCurrentProcessId());

    const size_t jobs = options.Jobs != 0 ? options.Jobs
                                          : std::max<size_t>(std::thread::hardware_concurrency(), 1);
    // Every row builds its SPIR-V first, `jobs` at a time; the WGSL translations the rows need
    // are collected and run concurrently afterwards, so no translation runs while a build can
    // still rewrite its package. The results are reported in row order whatever order the
    // builds and translations finish in.
    // The index and the record are rewritten from this run's rows only, so a file left by an
    // earlier cook never ships beside programs it does not describe.
    const fs::path programIndexPath = context.CacheRoot / kShaderProgramIndexFileName;
    RemoveMaterialCookOutputs(context.CacheRoot);
    WarnUnmatchedMeshLayoutMaterials(UnmatchedMeshLayoutMaterials(targets, context, options.MeshLayoutPairs));
    size_t pairVariants = 0;
    const std::vector<CookRow> rows =
        CookRows(targets, context, options.Web, options.WorldPassReach, options.MeshLayoutPairs, pairVariants);
    const std::vector<RowBuild> builds = BuildRows(rows, jobs, options.Web);
    size_t reused = 0;
    std::vector<VariantOutcome> outcomes;
    std::vector<Tools::WebWgslCookRequest> wgslRequests;
    FlatMap<std::string, size_t> wgslRequestByPackage;
    for (size_t index = 0; index < rows.size(); ++index)
    {
        const CookTarget& target = *rows[index].Target;
        const VariantRequest& variant = rows[index].Variant;
        const RowBuild& result = builds[index];
        VariantOutcome& outcome = outcomes.emplace_back();
        outcome.Label = target.Name + " [" + variant.Name + "]";
        if (!result.Success)
        {
            outcome.BuildErrors = result.Errors;
            continue;
        }
        std::string packagePath = result.PackagePath;
        if (options.ReuseCache && IsUnderRoot(packagePath, *options.ReuseCache))
        {
            std::string copyError;
            if (!CopyIntoCache(packagePath, *options.ReuseCache, context.CacheRoot, copyError))
            {
                outcome.BuildErrors = {copyError};
                continue;
            }
            ++reused;
        }
        outcome.Built = true;
        outcome.PackagePath = packagePath;
        if (!options.Web)
            continue;

        // BuildMaterialToShaderPackage has validated this content key and its
        // include dependencies, so variants that share a package share its
        // translation: it runs once in this run and is never taken from a prior one.
        if (const size_t* shared = wgslRequestByPackage.Find(outcome.PackagePath))
        {
            outcome.WgslRequest = *shared;
            outcome.SharesTranslation = true;
            continue;
        }
        outcome.WgslRequest = wgslRequests.size();
        Tools::WebWgslCookRequest& wgsl = wgslRequests.emplace_back();
        wgsl.ShaderCookScript = fs::absolute(options.ShaderCookScript);
        wgsl.ScratchDir = wgslScratch / (processTag + "-" + std::to_string(outcome.WgslRequest));
        wgsl.PackagePath = outcome.PackagePath;
        wgsl.VertexSource = result.VertexSource;
        wgsl.FragmentSource = result.FragmentSource;
        wgsl.Defines = result.Defines;
        wgsl.IncludeRoots = result.IncludeRoots;
        wgsl.DebugName = target.Name + "_" + variant.Name;
        wgslRequestByPackage.InsertOrAssign(outcome.PackagePath, outcome.WgslRequest);
    }

    // No result line prints until the batch ends, so say what is running.
    if (!wgslRequests.empty())
        std::cout << "MaterialVariantCook: translating " << wgslRequests.size() << " WGSL program(s) on "
                  << std::min(jobs, wgslRequests.size()) << " worker(s)\n"
                  << std::flush;
    const std::vector<std::string> wgslErrors = Tools::CookWebWgslBatch(wgslRequests, jobs);

    size_t cooked = 0;
    size_t webTranslationsReused = 0;
    std::vector<ShaderProgramIndex::Entry> programIndexEntries;
    FlatSet<std::string> programIndexSourceSet;
    for (size_t index = 0; index < outcomes.size(); ++index)
    {
        const VariantOutcome& outcome = outcomes[index];
        const std::string& material = rows[index].Target->Name;
        const std::string& variant = rows[index].Variant.Name;
        if (!outcome.Built)
        {
            std::cerr << ResultLines("  FAIL " + outcome.Label, outcome.BuildErrors);
            record.Failures.push_back({material, variant, Join(outcome.BuildErrors, "; ")});
            ++failed;
            continue;
        }
        if (outcome.WgslRequest != kNoWgslRequest && !wgslErrors[outcome.WgslRequest].empty())
        {
            std::cerr << ResultLines("  FAIL " + outcome.Label + " WGSL", {wgslErrors[outcome.WgslRequest]});
            record.Failures.push_back({material, variant, "WGSL: " + wgslErrors[outcome.WgslRequest]});
            ++failed;
            continue;
        }
        if (outcome.SharesTranslation)
            ++webTranslationsReused;
        ++cooked;
        if (std::optional<ShaderProgramIndex::Entry> entry =
                ProgramIndexEntry(builds[index], outcome.PackagePath, context.CacheRoot))
        {
            programIndexEntries.push_back(std::move(*entry));
            for (const std::string& source : builds[index].SourcePaths)
                programIndexSourceSet.Insert(source);
        }
        record.Packages.emplace_back(outcome.PackagePath);
        std::cout << ResultLines("  ok   " + outcome.Label + " -> " + outcome.PackagePath, {});
    }
    std::string programIndexError;
    const std::vector<fs::path> programIndexSources(programIndexSourceSet.begin(), programIndexSourceSet.end());
    if (!ShaderProgramIndex::Write(programIndexPath, programIndexEntries, programIndexSources, context,
                                   &programIndexError))
    {
        std::cerr << ResultLines("  FAIL program index", {programIndexError});
        ++failed;
    }

    const fs::path engineShaders = fs::absolute(options.EngineShaders);
    const std::vector<ComputeProgramRow> computeRows = ComputeProgramRows(engineShaders, options.Web);
    for (const ComputeProgramRow& row : computeRows)
    {
        std::string programError;
        std::string packagePath = BuildComputeProgram(row, context, programError);
        if (!packagePath.empty() && options.ReuseCache && IsUnderRoot(packagePath, *options.ReuseCache))
        {
            if (CopyIntoCache(packagePath, *options.ReuseCache, context.CacheRoot, programError))
                ++reused;
            else
                packagePath.clear();
        }
        if (packagePath.empty())
        {
            std::cerr << ResultLines("  FAIL " + row.Target + " [" + row.Variant + "]", {programError});
            record.Failures.push_back({row.Target, row.Variant, programError});
            ++failed;
            continue;
        }
        ++cooked;
        record.Packages.emplace_back(packagePath);
        std::cout << ResultLines("  ok   " + row.Target + " [" + row.Variant + "] -> " + packagePath, {});
    }
    // The export ships the packages of this record and warns of its failures; the "ok" and "FAIL"
    // rows are progress for a person.
    std::string recordError;
    if (!WriteMaterialCookRecord(context.CacheRoot, record, recordError))
    {
        std::cerr << ResultLines("  FAIL cook record", {recordError});
        ++failed;
    }

    const bool verify = options.Verify && failed == 0;
    size_t unserved = 0;
    if (verify)
    {
        // Exactly what the shipped runtime does: resolve every variant with no
        // compiler in reach. A miss here means the cook wrote an entry the
        // runtime does not address — the failure mode this whole path exists to
        // prevent, and one a compiler-present run would have papered over.
        ShaderCompileService::SetCompilerAvailable(false);
        // The cook's own cache is what ships, so it alone must serve every variant.
        context.ReadOnlyCacheRoots.clear();
        const std::vector<RowBuild> resolved = BuildRows(rows, jobs, false);
        for (size_t index = 0; index < rows.size(); ++index)
        {
            const CookTarget& target = *rows[index].Target;
            const VariantRequest& variant = rows[index].Variant;
            const RowBuild& result = resolved[index];
            // The WGSL lives in the package on disk, not in the build
            // result: the compile service's SPIR-V-shaped result carries no
            // WGSL, and a browser build substitutes the chunks at parse
            // time. Checking the shipped artifact is the honest check.
            bool servable = result.Success;
            if (servable && options.Web)
            {
                ShaderPackage pkg{};
                std::string loadError;
                servable = LoadShaderPkg(result.PackagePath, ShaderSourceKind::SpirV, pkg, &loadError)
                           && pkg.wgslStages.count("vs") != 0
                           && pkg.wgslStages.count("fs") != 0;
            }
            if (servable)
                continue;
            std::cerr << ResultLines("  UNSERVED " + target.Name + " [" + variant.Name + "]" +
                                         (result.Success ? " (no WGSL chunks in the package)" : ""),
                                     result.Errors);
            ++unserved;
        }
        for (const ComputeProgramRow& row : computeRows)
        {
            std::string programError;
            if (!BuildComputeProgram(row, context, programError).empty())
                continue;
            std::cerr << ResultLines("  UNSERVED " + row.Target + " [" + row.Variant + "]", {programError});
            ++unserved;
        }
        // The runtime finds a cooked variant through the index before it composes anything.
        for (const std::string& missing : UnservedByProgramIndex(programIndexPath, programIndexEntries, context))
        {
            std::cerr << ResultLines("  UNSERVED program index", {missing});
            ++unserved;
        }
        ShaderCompileService::SetCompilerAvailable(true);
    }

    // The export reads the lines below from this output: every line the cook logged is written
    // before them, and the logger's drain thread is joined, so none can follow them or be cut
    // short when the process exits.
    Logger::Log::Shutdown();
    if (unserved != 0)
    {
        std::cerr << "MaterialVariantCook: " << unserved
                  << " cooked variant(s) are NOT servable without a compiler\n";
        return 1;
    }
    if (verify)
        std::cout << "verify: every cooked variant resolves with no compiler\n";
    std::cout << "MaterialVariantCook: " << ProgramIndexServedDevicesLine(programIndexEntries) << "\n";
    if (!options.MeshLayoutPairs.empty())
        std::cout << "MaterialVariantCook: " << pairVariants << " variant(s) added by "
                  << options.MeshLayoutPairs.size() << " mesh layout pair(s)\n";
    std::cout << "MaterialVariantCook: " << cooked << " variant(s) cooked from " << targets.size()
              << " material(s) into " << context.CacheRoot << "\n";
    if (options.ReuseCache)
        std::cout << "MaterialVariantCook: " << reused << " variant(s) reused from "
                  << *options.ReuseCache << " instead of compiled\n";
    if (options.Web)
        std::cout << "MaterialVariantCook: reused " << webTranslationsReused
                  << " shared WGSL translation(s) within this run\n";
    if (failed != 0)
    {
        std::cerr << "MaterialVariantCook: " << failed << " variant(s) failed\n";
        return 1;
    }
    return 0;
}

} // namespace

// RunCook takes the arguments as UTF-8. Windows hands a narrow main its arguments in the ANSI code
// page, which cannot spell every path, so the wide arguments are converted instead.
#if defined(_WIN32)
int wmain(int argc, wchar_t** argv)
{
    return RunCook(GameEngine::Utf8Arguments(argc, argv));
}
#else
int main(int argc, char** argv)
{
    return RunCook(std::vector<std::string>(argv + 1, argv + argc));
}
#endif
