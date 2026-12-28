#pragma once

#include "Rendering/Materials/MaterialBuildContext.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace GameEngine
{
namespace Rendering
{
struct WorldPassViewReach;
enum class VertexAttributeFlags : uint32_t;
}
enum class MaterialAlphaMode : uint32_t;
struct MaterialDocument;

/// MaterialVariantCook beside this executable, or empty when it is missing. The Editor build
/// stages it into `<bin>/Tools` (ge_set_output_tools), a sibling of the Apps/ tree the Editor is
/// staged into.
std::filesystem::path FindMaterialVariantCook();

/// A root of material assets the cook scans beside the project, and the alias the runtime mounts
/// it under (a package's alias).
struct MaterialCookScanRoot
{
    std::filesystem::path Path;
    std::string Alias;
};

/// The roots the material cook names its materials under (MaterialSourceIdentityKey): `project` as "project",
/// then each of `scanRoots` under its alias. The export names a shipped material under the same roots.
std::vector<Rendering::MaterialBuildContext::AssetSourceRoot> MaterialCookAssetSourceRoots(
    const std::filesystem::path& project, std::span<const MaterialCookScanRoot> scanRoots);

/// What a desktop export's material cook reads and where it writes.
struct DesktopMaterialCookInputs
{
    /// The project's asset root, mounted as "project".
    std::filesystem::path ProjectAssets;
    /// The engine shader tree the export ships (the adapters and includes the runtime composes
    /// against, byte for byte).
    std::filesystem::path EngineShaders;
    /// Shader roots of the engine modules and enabled packages, as the runtime lists them.
    std::vector<std::filesystem::path> PackageShaderDirs;
    /// Enabled packages' asset roots. The cook compiles every material under them and under
    /// `ProjectAssets`, and they name the aliases of their materials' graph surfaces.
    std::vector<MaterialCookScanRoot> ScanRoots;
    /// The shader cache the editor compiles into; a program it holds is copied into `Cache` instead
    /// of compiled. Empty when the editor has none.
    std::filesystem::path ReuseCache;
    /// The cook's own cache. It persists between exports, so an unchanged material is not
    /// compiled again; the export ships only the packages the cook names.
    std::filesystem::path Cache;
    /// The world passes the project reaches (WriteWorldPassViewReach). A mesh material's rows for them replace
    /// the table's world passes. Empty when the export could not read them: the cook then cooks its table only.
    std::filesystem::path WorldPassReach;
    /// The (material, vertex layout) pairs the shipped meshes draw (ReadMeshLayoutPairsFile). The cook makes each
    /// pair's rows. Empty when the export wrote no pairs: the cook then cooks the fixed layouts only.
    std::filesystem::path MeshLayouts;
    /// The folder of the shipped imported materials' sets (WriteImportedMaterialTargets). The cook makes one target
    /// for each document in it. Empty when every shipped imported material draws with a stand-in.
    std::filesystem::path ImportedMaterials;
    /// The staged textures with their GUIDs (WriteMaterialCookTextures). The cook resolves a Mask material's albedo
    /// in them and draws it as Opaque by the Player's rule (MaskDemotionOf). Empty when the export wrote none: the cook
    /// then cooks both sets of a Mask material that may draw as Opaque.
    std::filesystem::path Textures;
};

/// The components that turn on an effect of a world pass's views (ReadWorldPassViewReach).
inline constexpr std::string_view kDDGIVolumeComponent = "DDGIVolume";
inline constexpr std::string_view kAmbientOcclusionComponent = "AmbientOcclusionEffect";
inline constexpr std::string_view kHeightFogComponent = "HeightFogEffect";
inline constexpr std::string_view kScreenSpaceReflectionsComponent = "ScreenSpaceReflectionsEffect";
inline constexpr std::string_view kOceanSurfaceComponent = "OceanSurface";
/// Every component that ReadWorldPassViewReach reads. Add a new effect's component here too.
inline constexpr std::array<std::string_view, 5> kWorldPassReachComponents = {
    kDDGIVolumeComponent, kAmbientOcclusionComponent, kHeightFogComponent, kScreenSpaceReflectionsComponent,
    kOceanSurfaceComponent};

/// A staged texture and the GUID the Player's registry holds for it.
struct MaterialCookTexture
{
    std::string Guid;
    std::filesystem::path Path;
};

/// Writes `textures` to `path`, one "<guid>\t<path>" line for each, in the form ReadMaterialCookTexturesFile reads.
/// False, with `error` naming the file, when it cannot be written.
bool WriteMaterialCookTextures(const std::filesystem::path& path, std::span<const MaterialCookTexture> textures,
                               std::string& error);

/// The textures in `path` (WriteMaterialCookTextures). Clears `error` first. Empty, with `error` naming the file, the
/// line and the fix, when the file cannot be read or a line does not parse.
std::vector<MaterialCookTexture> ReadMaterialCookTexturesFile(const std::filesystem::path& path, std::string& error);

/// The enabled world passes of the render graph `graphJson`, each with the effects that the staged scenes and
/// prefabs can turn on in its views. `components` are the component names of those scenes and prefabs
/// (AssetCollector::CollectComponentNames), and those the game's scripts name (AddReachComponentsOfScripts).
/// Empty when the graph does not parse or has no enabled world pass.
std::vector<Rendering::WorldPassViewReach> ReadWorldPassViewReach(std::string_view graphJson,
                                                                  const std::unordered_set<std::string>& components);

/// The names of kWorldPassReachComponents that the bytes of a script file hold, as UTF-8 or as UTF-16LE text. A
/// native module holds a component's type name; a managed assembly holds a type reference (UTF-8) or a string
/// literal (UTF-16LE); a Player source or header holds the name as text.
std::vector<std::string_view> ReachComponentsNamedIn(std::string_view bytes);

/// Adds every component of kWorldPassReachComponents to `components`.
void AddEveryReachComponent(std::unordered_set<std::string>& components);

/// Adds to `components` the reach components that the script files `binaries` name (ReachComponentsNamedIn).
/// A file it cannot read counts as naming every reach component: false, with `unread` set to that file.
bool AddReachComponentsOfScripts(std::span<const std::filesystem::path> binaries,
                                 std::unordered_set<std::string>& components, std::filesystem::path& unread);

/// Adds to `components` the reach components that the NuGet package assemblies `assemblies`, which the scripts
/// link, name. It searches only an assembly that references the engine's binding assembly, because only such an
/// assembly can name a component. A file it cannot read counts as naming every reach component: false, with `unread`
/// set to that file.
bool AddReachComponentsOfLinkedAssemblies(std::span<const std::filesystem::path> assemblies,
                                          std::unordered_set<std::string>& components, std::filesystem::path& unread);

/// The IL assembly that the NativeAOT publish of the project in `aotProjectDir` compiles from the game's C# sources
/// (NativeAotPublishLaunch). The engine's assemblies are only references of it.
std::filesystem::path NativeAotCompiledScripts(const std::filesystem::path& aotProjectDir);

/// The places of the managed assemblies that hold a game's own C# code in an export.
struct ScriptAssemblyPlaces
{
    bool HasProjectScripts = false;
    /// A development export's own compile of the project's scripts (GameEngine.Scripts.dll). Its Dependencies folder
    /// holds the NuGet assemblies that the scripts link.
    std::filesystem::path ProjectAssemblyDir;
    /// The package runtime C# modules, and the editor's compile of them, which a development export ships.
    std::vector<std::string> PackageAssemblyNames;
    std::filesystem::path PackageAssembliesDir;
    /// A shipping export's NativeAOT publish, empty for a development export, and the prebuilt package assemblies
    /// that it links.
    std::filesystem::path NativeAotProjectDir;
    std::vector<std::filesystem::path> PrebuiltPackageAssemblies;
};

/// The managed assemblies of a game's own scripts as the export ships them. A development export: the project's
/// GameEngine.Scripts.dll when `HasProjectScripts` or when the file is in `ProjectAssemblyDir` (the compile reads the
/// bound asset root, which can be another folder), and `<PackageAssembliesDir>/<name>.dll` for each package name. A
/// shipping export: the publish's IL (NativeAotCompiledScripts) and the prebuilt package assemblies, because the
/// editor's compile can be older than the sources that the publish compiles. Never the engine's binding assembly: it
/// names every component.
std::vector<std::filesystem::path> ManagedScriptAssemblies(const ScriptAssemblyPlaces& places);

/// A native code module that an export ships: the project's own or a package's.
struct ExportNativeModule
{
    /// The name that the export's warning gives: the package module's name, or the project folder.
    std::string Name;
    /// The module files that the export can ship: a package's prebuilt module and the one its build record names.
    std::vector<std::filesystem::path> Binaries;
    /// A build record names the module file by a path that is not UTF-8.
    bool RecordPathUnreadable = false;
};

/// The script code of an export that the world pass reach reads.
struct ExportScriptCode
{
    std::vector<ExportNativeModule> NativeModules;
    /// The managed assemblies. None for a shipping export: it reads its publish before it removes it.
    std::optional<ScriptAssemblyPlaces> Managed;
    /// The game's own Player sources (BuildSettings::userCppSources), which the Player compiles.
    std::vector<std::filesystem::path> PlayerSources;
};

/// The files of an export's script code that the reach reads, and the first module with no file to read.
struct ExportScriptFiles
{
    std::vector<std::filesystem::path> Files;
    /// The NuGet assemblies that a development export's scripts link (AddReachComponentsOfLinkedAssemblies).
    std::vector<std::filesystem::path> LinkedAssemblies;
    std::string Unfound;
};

/// The files that the world pass reach reads for `code`: each native module's binaries, the managed assemblies
/// (ManagedScriptAssemblies) and every .dll of the Dependencies folder beside the project's assembly, the Player
/// sources, and each header that they include. A header is found as the Player's compile finds it: a quoted name in
/// the including file's folder, then any name in a folder that holds a Player header. So an engine header's own
/// includes, which name files from the engine's include folders, are followed only when its own folder holds them.
/// Each file is read once, also through a folder link. A module with no binary, or with a record path that is not
/// UTF-8, gives its name to `Unfound`. A Player source that cannot be read stays in `Files`, and a Dependencies folder
/// that cannot be listed gives `<folder>/*.dll` to `LinkedAssemblies`, so the read that follows counts it as unread.
ExportScriptFiles ExportScriptFilesToRead(const ExportScriptCode& code);

/// Adds to `components` the reach components of an export's scripts: those that `files` name (`LinkedAssemblies`
/// through AddReachComponentsOfLinkedAssemblies) and `publishComponents`, which a shipping export read from its
/// NativeAOT publish. Every reach component when `files.Unfound` (the name of a code module with no built binary) is
/// set, a file cannot be read, or `publishUnread` is set. The export's warning that says so and what to do, empty
/// when it read every script.
std::string AddExportScriptReach(const ExportScriptFiles& files,
                                 const std::unordered_set<std::string>& publishComponents,
                                 const std::filesystem::path& publishUnread,
                                 std::unordered_set<std::string>& components);

/// Writes `reaches` to `path`, one line for each world pass, in the form ReadWorldPassViewReachFile reads.
/// False, with `error` naming the file, when it cannot be written.
bool WriteWorldPassViewReach(const std::filesystem::path& path,
                             const std::vector<Rendering::WorldPassViewReach>& reaches, std::string& error);

/// The reaches in `path` (WriteWorldPassViewReach). Clears `error` first. Empty, with `error` naming the file,
/// the line and the fix, when the file cannot be read or a line does not parse.
std::vector<Rendering::WorldPassViewReach> ReadWorldPassViewReachFile(const std::filesystem::path& path,
                                                                      std::string& error);

/// A material and a vertex layout a shipped mesh draws it with that no layout of kPrewarmMeshLayouts is.
struct MeshLayoutPair
{
    std::string Material;
    Rendering::VertexAttributeFlags Layout{};
    auto operator<=>(const MeshLayoutPair&) const = default;
};

/// The name of the cook's stand-in for a material embedded in a model, one per alpha mode: "engine-default-pbr",
/// "engine-default-pbr-mask" or "engine-default-pbr-blend". The export's pairs and the cook's targets both take it.
/// No identity key has this form: each holds a '/'.
std::string ImportedMeshMaterialName(MaterialAlphaMode alphaMode);

/// The name of the cook's target for `document`, the material that a model's material slot converts to. It is the
/// stand-in's name when the document composes the stand-in's programs. Otherwise it is that name, then the
/// document's material keywords in hexadecimal, then "-no-vertex-color" when it ignores vertex color.
std::string ImportedMeshMaterialName(const MaterialDocument& document);

/// Removes `folder`, then writes into it one "<ImportedMeshMaterialName>.material" for each set of `documents` that
/// no stand-in cooks: one document for each distinct name. Returns the folder, or empty when no document needs a
/// target of its own (no folder is written) or, with `error` naming the file, when a file cannot be written.
std::filesystem::path WriteImportedMaterialTargets(const std::filesystem::path& folder,
                                                   std::span<const MaterialDocument> documents, std::string& error);

/// The pairs in `path`, one "<layout in hexadecimal>\t<material>" line for each, as the export writes them. Clears
/// `error` first. Empty, with `error` naming the file, the line and the fix, when the file cannot be read or a line
/// does not parse.
std::vector<MeshLayoutPair> ReadMeshLayoutPairsFile(const std::filesystem::path& path, std::string& error);

/// The command line of a desktop cook of `inputs`, every cooked variant verified as a runtime
/// without a compiler resolves it.
std::vector<std::string> DesktopMaterialCookArguments(const DesktopMaterialCookInputs& inputs);

/// The folders that hold the shader packages of a desktop export: the engine shader tree, the package
/// shader roots, the cook's cache and the editor's cache. A reader scans each with its subfolders, so
/// a folder inside another one is left out.
std::vector<std::filesystem::path> DesktopShaderPackageRoots(const DesktopMaterialCookInputs& inputs);

/// The cook inputs of a desktop export staged at `contentRoot`, for the project at `projectRoot` and its
/// enabled packages' asset roots. The cook reads the project assets and the engine shaders the export
/// staged, so its program index names only the shader sources the game ships. The caller sets `ReuseCache`.
DesktopMaterialCookInputs ExportMaterialCookInputs(const std::filesystem::path& contentRoot,
                                                   const std::filesystem::path& projectRoot,
                                                   const std::vector<MaterialCookScanRoot>& packageRoots);

/// One failure of a cook, as its "FAIL" row names it: a variant that did not cook, or a material that
/// did not load or prepare. For a material, `Variant` is empty. `Material` is the path of a project material and
/// the name of a material the cook makes itself. `Reason` is the error, for a variant the compiler's output too.
struct MaterialCookFailure
{
    std::string Material;
    std::string Variant;
    std::string Reason;
};

/// What one cook into a cache produced, in the cook's row order. The file `cook-record.txt` in a cook's
/// cache holds the record of the last cook into that cache. The cook writes it after its last row, also
/// when rows failed. A record with no rows is a cook of no material; no file is a cook that stopped
/// before its rows. Its first line is `material-cook-record`, then one tab-separated row per line:
/// `package <path>`, `failed <material> <variant> <reason>`, `world-pass-reach <path>`, `mesh-layouts <path>` or
/// `imported-materials <path>`, UTF-8.
struct MaterialCookRecord
{
    /// The shader packages to ship, each once.
    std::vector<std::filesystem::path> Packages;
    std::vector<MaterialCookFailure> Failures;
    /// The world pass reach file the cook was given (--world-pass-reach). Empty when it was given none.
    std::filesystem::path WorldPassReach;
    /// The mesh layout pairs file the cook was given (--mesh-layouts). Empty when it was given none.
    std::filesystem::path MeshLayouts;
    /// The imported materials folder the cook was given (--imported-materials). Empty when it was given none.
    std::filesystem::path ImportedMaterials;
};

/// Writes `record` (`cook-record.txt`) into `cookCache`, each package once, through a
/// temporary sibling, so a reader sees the whole record or none. Returns false with `error` on failure.
bool WriteMaterialCookRecord(const std::filesystem::path& cookCache, const MaterialCookRecord& record,
                             std::string& error);

/// The record of the last cook into `cookCache`. Empty when there is no record or the file is not one.
std::optional<MaterialCookRecord> ReadMaterialCookRecord(const std::filesystem::path& cookCache);

/// Deletes the cook record and the program index (ShaderProgramIndex) from `cookCache`, so a cook
/// that stops before its rows leaves neither from an earlier cook.
void RemoveMaterialCookOutputs(const std::filesystem::path& cookCache);

/// What an export takes from its cook into a cache: the record when the cook wrote one, the warning
/// of a cook that failed, and the error that stops the export.
struct MaterialCookOutcome
{
    std::optional<MaterialCookRecord> Record;
    std::string Warning;
    std::string Error;
};

/// The outcome of a cook into `cookCache` that exited with `exitCode` and printed `outputTail` last. The warning
/// names 5 failed materials of the record with their errors, then the count of the rest and the record's path.
/// A cook that exits 0 and writes no record gives an error.
MaterialCookOutcome ReadMaterialCookOutcome(const std::filesystem::path& cookCache, int exitCode,
                                            std::string_view outputTail);

/// Copies each of `packages`, which lie under `cookCache`, to the same path under `bundleCache`
/// (its content-key directory included), the read-only cache a packaged game probes
/// (ApplicationPaths::GetBundledShaderCacheRoot), and the cook's program index (ShaderProgramIndex) beside
/// them when it wrote one. Returns false with `error` naming the package that is not on disk, the
/// file that could not be copied, or a package outside `cookCache`.
bool StageCookedShaderPackages(const std::vector<std::filesystem::path>& packages,
                               const std::filesystem::path& cookCache, const std::filesystem::path& bundleCache,
                               std::string& error);

} // namespace GameEngine
