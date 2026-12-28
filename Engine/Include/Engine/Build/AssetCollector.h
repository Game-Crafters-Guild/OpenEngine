#pragma once

#include "AssetCore/Asset.h"
#include "AssetCore/DepEdge.h"
#include "AssetCore/GUID.h"
#include "Engine/Build/ShipRules.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace GameEngine {

class AssetManager;
class AssetRegistry;
namespace Engine::UI {
class FontFamilyIndex;
}
namespace Rendering {
enum class ShaderSourceKind : uint8_t;
}
struct ResolvedPackage;

/// A single entry in the build asset manifest.
struct AssetManifestEntry
{
    // The GUID that AssetRegistry::ResolveGuid gives for each GUID of the asset. A renamed asset has more than one, and
    // files can name it by any of them, but it has one entry.
    GUID guid;
    AssetType type = AssetType::Unknown;
    std::filesystem::path sourcePath;  // absolute path to editor-format file
    std::filesystem::path outputPath;  // relative path in output folder (e.g. "Assets/Textures/foo.png")
    // Owning asset-source alias ("project", "editor", or a package alias).
    // Package-owned entries stage under Packages/<alias>/Assets/ and are written
    // into that package's own .assetmanifest — each mount stays an independent
    // GUID namespace in the shipped game. Empty is treated as "project".
    std::string sourceAlias;
    // The edges that the collection read from the file. Set for every Scene and Prefab entry: the texture
    // cook reads which textures the file names as a terrain heightmap from them.
    std::optional<std::vector<DepEdge>> dependencyEdges;

    // Future baking fields (reserved, not populated yet):
    // std::string processorId;        // e.g. "TextureCompressor", "MeshOptimizer"
    // std::filesystem::path bakedPath; // populated by processor, replaces sourcePath during copy
};

/// Collection of assets to include in a build.
struct AssetManifest
{
    std::vector<AssetManifestEntry> entries;

    // GUIDs the dependency walk referenced but could not resolve to metadata
    // (typically assets of a disabled or unresolved package — their mounts are
    // absent). Build validation attributes these to their owning package and
    // fails loudly instead of shipping a scene with dangling references.
    std::vector<GUID> unresolvedDependencies;

    const AssetManifestEntry* FindByGuid(const GUID& guid) const;
    bool ContainsGuid(const GUID& guid) const;
};

/// Collects assets required for a game build by walking the dependency graph
/// transitively from scene roots.
///
/// Design notes:
/// - AssetRegistry::GetDependencies() returns only direct deps. This class
///   walks recursively with cycle detection to build the transitive closure.
/// - C# scripts and native code are NOT scanned for asset references (blind
///   spot): a package lists what its code loads under runtimeAssets
///   (CollectPackageRuntimeAssets); a project references it from a built scene or
///   sets its folder to Always ship (ShipRules).
/// - Engine shaders are not GUID-tracked and must be copied separately
///   by the BuildPipeline (not via AssetCollector).
/// - A baking step registered at PreAssetCopy can rewrite manifest entries.
class AssetCollector
{
public:
    explicit AssetCollector(AssetManager& assetManager);
    ~AssetCollector();

    /// Everything a game export ships from the mounted sources, on every target (the
    /// desktop BuildPipeline and the Web export): the walk from `scenePaths` and from each
    /// project asset whose ship rule (ShipRules: its own kv rule, else the folder files under
    /// `projectAssetRoot`) is Always, the render pipeline `renderPipelinePath` names, the runtime
    /// humanoid profile, the default game UI font and the UI module's control assets.
    /// Every entry passed IsShippableContent, and no project entry is Never. False with
    /// `outError` set (one sentence per line) when a folder file or a stored rule is not valid, a
    /// scene in the list or an engine default is Never, a scene in the list is not in the registry (the
    /// sentence names each), a walk reaches a Never asset (the sentence names the chain), the scenes and
    /// the Always assets give nothing to ship (the text names the scene list and each listed scene that
    /// never ships, with the reason), the render pipeline cannot ship or does not compile, or the humanoid
    /// profile or the font cannot ship. `outWarnings` receives what ships incomplete (a font family that a
    /// shipped sheet names and no face supplies, a shipped file that does not parse), and each asset whose own
    /// Never rule keeps it out of an Always folder.
    bool CollectGameContent(const std::vector<std::string>& scenePaths, const std::string& renderPipelinePath,
                            const std::filesystem::path& projectAssetRoot, AssetManifest& outManifest,
                            std::vector<std::string>& outWarnings, std::string& outError);

    /// The ship rules the last CollectGameContent read, so later export steps check against the same rules.
    const ShipRules& GetShipRules() const { return m_ShipRules; }
    /// Check later walks against `rules`, which an earlier collection of the same export read: one export has one set
    /// of ship rules. CollectGameContent reads its own.
    void SetShipRules(const ShipRules& rules) { m_ShipRules = rules; }
    /// A sentence for each Never asset a shipped asset uses, each missing edited rig file, each shipped file that
    /// this collector's walks could not open, one for the listed scenes the registry does not hold, and one for a
    /// render pipeline that cannot ship. An export fails on any.
    const std::vector<std::string>& ShipErrors() const { return m_ShipErrors; }

    /// The export error for a file that it ships and cannot open or copy from: one for a file that is gone, one
    /// for a file that is there and cannot be read. The text for a gone file names `usedBy`, the chain of display
    /// paths that reached it, when that is not empty.
    static std::string DescribeUnreadable(const std::filesystem::path& path, std::string_view usedBy);

    /// The ship rules of an export: the folder rules and the own asset rules that the store of `sourceAlias`, mounted
    /// at `sourceRoot`, holds (ShipRules::LoadForExport). Adds a sentence to `outErrors` for each rule that is not
    /// valid, and one when rules exist and the export's root `ruleRoot` is not `sourceRoot`; the export fails on any.
    static ShipRules LoadShipRules(const AssetRegistry& registry, std::string_view sourceAlias,
                                   const std::filesystem::path& ruleRoot, const std::filesystem::path& sourceRoot,
                                   std::vector<std::string>& outErrors);

    /// The assets of `sourceAlias`, mounted at `sourceRoot`, that ship by an Always rule of `rules`: shippable content
    /// (IsShippableContent), sorted by path. Adds a line to `outWarnings` for each asset whose own Never rule keeps it
    /// out of an Always folder. Reads only the registry, so it can run on a job.
    static std::vector<GUID> FindAlwaysShipped(const AssetRegistry& registry, std::string_view sourceAlias,
                                               const ShipRules& rules, const std::filesystem::path& sourceRoot,
                                               std::vector<std::string>& outWarnings);

    /// Build a manifest by walking transitive dependencies from scene roots. A listed scene that the registry does
    /// not hold adds a ship error that names it.
    AssetManifest CollectFromScenes(const std::vector<std::string>& scenePaths);

    // Runtime auto-import can need the default without an authored dependency
    // edge. Append it after the project's collection, with its real identity.
    bool CollectRuntimeHumanoidProfile(AssetManifest& manifest);

    /// Append the default game UI font (GameUIHost::kDefaultFontPath). The Player reads it by
    /// path from its asset root with no authored dependency edge, and once its font resolver
    /// is installed there is no system-font fallback, so a game without it draws no text. It
    /// is the editor's font unless the project supplies its own copy at that path, so the path
    /// is resolved across the mounts like the render pipeline. Already collected is true; a
    /// path no mount supplies, or one that is not shippable content, is false.
    bool CollectDefaultUIFont(AssetManifest& manifest);

    /// Append the UI module's control assets (UI::kControlAssetPaths): the stylesheets and
    /// layouts a control requests by path in its constructor, so no scene references them, and
    /// the icons they reference.
    /// Each path resolves in the staged engine mount when it is mounted, as the control's
    /// request does. Returns the paths no mount supplies, for the build to warn about.
    std::vector<std::string> CollectUIControlAssets(AssetManifest& manifest);

    /// Append the render pipeline game.config names, with the assets it references by
    /// GUID or by path, whichever way the rest of the manifest was collected. The Player
    /// resolves that asset path through the shipped .assetmanifest, and the pipeline is
    /// usually the editor's default rather than a project asset, so the path is resolved
    /// across the mounts (a project copy shadows the editor's). An empty path is nothing
    /// to collect (true). False, with a ship error that names the path and the fix, for a path
    /// that no mount supplies, one that the registry does not hold or gives another file for, and
    /// one that is not shippable content.
    bool CollectRenderPipeline(const std::string& renderPipelinePath, AssetManifest& manifest);

    /// The shader source that the exported game's device reads: SPIR-V by default, WGSL for a web export.
    /// CollectGameContent compiles the shipped render pipeline for it.
    void SetPipelineShaderSource(Rendering::ShaderSourceKind source) { m_PipelineShaderSource = source; }

    /// Compile the render pipeline file `source`, which the export ships as `pipelinePath`, as the Player compiles
    /// it at its start. Empty when the compile has no error; else one export error that names the pipeline, each
    /// compile error once and the fix (the Player does not start with such a pipeline). Each compile warning is
    /// logged. A pass whose type only the project's or a package's code registers is not checked, and neither is a
    /// pass that reads what it writes. With such a pass, an unresolved or unwritten resource name is no error: one
    /// line in `outWarnings` names the unchecked types.
    static std::string RenderPipelineShipError(const std::filesystem::path& source, std::string_view pipelinePath,
                                               Rendering::ShaderSourceKind shaderSource,
                                               std::vector<std::string>* outWarnings = nullptr);

    /// The components the manifest's scenes and prefabs assign fields of
    /// (SceneAssetParser::CollectComponentNames over each Scene entry's file).
    static std::unordered_set<std::string> CollectComponentNames(const AssetManifest& manifest);

    /// Append what one enabled package ships beyond the assets the scenes reach,
    /// each with its own dependency closure: every shippable asset under its
    /// Shaders/ folder (a material names its shaders by path under each source's
    /// Shaders/, which gives the walk no edge), and the files and folders its
    /// manifest's runtimeAssets lists for each component in `usedComponents` (what
    /// its code loads by path). Returns the listed paths no asset of the mounted
    /// package matched, as "<component>: <path>", for the build to warn about.
    std::vector<std::string> CollectPackageRuntimeAssets(const ResolvedPackage& package,
                                                         const std::unordered_set<std::string>& usedComponents,
                                                         AssetManifest& manifest);

    /// The warnings of this collector's walks since its last collection began: each font family that no face
    /// supplies, and each added file that does not parse. The package step adds them to the export's warning list,
    /// as CollectGameContent adds its own to outWarnings.
    const std::vector<std::string>& WalkWarnings() const;

    /// Output-layout mapping for a package-owned asset: Packages/<alias>/Assets/<rel>.
    /// Per-alias subdirectories are what make same-relative-path assets from
    /// different mounts collision-free in the staged output, and each package's
    /// Assets/ dir is a sibling of the project's Assets/ so the shipped package
    /// mounts never nest (RejectOverlappingRoots holds in the Player).
    static std::filesystem::path PackageAssetOutputPath(std::string_view alias,
                                                        const std::filesystem::path& relPath);

    /// True if a path may ship in a redistributable game bundle. Excludes C++/C#
    /// source, project/build files (.csproj/.sln/obj/bin), dotfiles (.DS_Store),
    /// and any path with an Editor/ segment — the editor-only asset folder
    /// convention (any folder named Editor/ under a project's or package's asset
    /// root is mounted in the editor but never staged). Shader sources are
    /// content and pass. Callers pass source-root-RELATIVE paths so the Editor/
    /// deny scopes to segments under the owning root. Shared by the collector
    /// and BuildPipeline's last-resort raw directory walk.
    static bool IsShippableContent(const std::filesystem::path& path);

private:
    struct SourceRootEntry
    {
        std::string Alias;
        std::filesystem::path Root;
    };

    // Which nodes of a walk read their edges from the file again instead of from the registry. A scene or
    // prefab is always read from its file.
    enum class EdgeRefresh : uint8_t
    {
        Root,
        EveryNode,
    };

    // Adds `root` and what it uses. With ship rules loaded, the walk does not add a Never asset
    // or follow its edges; it adds a sentence that names the chain to m_ShipErrors. It does not follow the
    // edges of an added file that it cannot open, and adds a sentence that names the file.
    void WalkDependencies(const GUID& root, AssetManifest& manifest, EdgeRefresh refresh = EdgeRefresh::Root);
    // Walks from every shippable project asset whose ship rule is Always. Adds a line to `outWarnings`
    // for each asset whose own Never rule keeps it out of an Always folder.
    void CollectAlwaysShipped(AssetManifest& manifest, std::vector<std::string>& outWarnings);
    // Walks from the retarget map of each pair of models that ships: a character finds its map by the two models, so no
    // edge names it. Adds a line to `outWarnings` for a map whose target ships and whose source does not, for a map
    // that a Never rule keeps out, for a map that no character can use and for a second map of a pair that does not ship.
    void CollectRetargetMaps(AssetManifest& manifest, std::vector<std::string>& outWarnings);
    // The display paths from the walk's root to `node`. `reachedFrom` holds the asset whose edge first reached
    // each node.
    std::vector<std::string> ChainTo(const FlatMap<GUID, GUID>& reachedFrom, const GUID& node);
    bool IsNeverShipped(const GUID& guid);
    bool TryAddAsset(const GUID& guid, AssetManifest& manifest);
    // True when `manifest` has an entry for the asset that `guid` names.
    bool IsCollected(const GUID& guid, const AssetManifest& manifest) const;
    // The edges read from the file of `guid` in this collection, each to the GUID that the entry of its target has. The
    // file is read once.
    const std::vector<DepEdge>& FreshEdges(const GUID& guid);
    // The path of `meta` in the mount that owns it (the deepest root that holds it; a relative record is the
    // project's), and that mount's alias in `outAlias`. A path outside every root gives its file name.
    std::filesystem::path MountRelativePath(const AssetMetadata& meta, std::string& outAlias) const;
    // The font families that the style sheet or the layout's inline styles name, read from its file once a collection.
    const std::vector<std::string>& NamedFontFamilies(const AssetMetadata& meta);
    // Adds to `deps` each face that ships of each family that the sheet or layout names, as the game's font resolver
    // reads the family. A family with no face to ship adds one warning that names the family and the file.
    void AddNamedFontFaces(const AssetMetadata& meta, std::vector<GUID>& deps);
    // Adds to `deps` each texture that the renderer takes by its path for the material `meta`, because the GUID of the
    // entry names no asset (TextureService::ResolveTextureRefGuid), in place of that GUID. Reads the file once a
    // collection, only when an edge names no asset, and then adds one warning for each such entry.
    void AddTexturesFoundByPath(const AssetMetadata& meta, std::vector<GUID>& deps);
    // True when the mounts resolve the path of the face `face` to another file: a project copy shadows the
    // editor's face at the same path, and the game reads only the project copy.
    bool IsShadowedFace(const AssetMetadata& face) const;

    AssetManager& m_AssetManager;
    // Project-source root: anchor for relative metadata paths.
    std::filesystem::path m_ProjectAssetRoot;
    // All registered sources, so absolute paths from any mount (project,
    // packages, editor) relativize against their own root — the deepest
    // matching root wins — and the entry records its owning alias.
    std::vector<SourceRootEntry> m_SourceRoots;
    // The project's ship rules while CollectGameContent runs, and the errors they raise.
    ShipRules m_ShipRules;
    std::vector<std::string> m_ShipErrors;
    // Zero is SpirV.
    Rendering::ShaderSourceKind m_PipelineShaderSource{};
    // Edges read from the file in this collection (every scene and prefab, every node of an EdgeRefresh::EveryNode
    // walk), and the font families of each sheet and layout, so each file is read once for each. CollectFromScenes
    // starts a collection and clears both.
    FlatMap<GUID, std::vector<DepEdge>> m_FreshEdges;
    FlatMap<GUID, std::vector<std::string>> m_NamedFontFamilies;
    // For each material of this collection, the GUID of each entry that names no asset and the texture that its path
    // gives (AddTexturesFoundByPath).
    FlatMap<GUID, std::vector<std::pair<GUID, GUID>>> m_TexturesFoundByPath;
    // The game's family table over the registry's fonts, built at the first family a collection reads.
    std::unique_ptr<Engine::UI::FontFamilyIndex> m_FontFamilies;
    // The "family in file" pairs a collection has warned about, and the walk warnings, for outWarnings.
    FlatSet<std::string> m_WarnedFontFamilies;
    std::vector<std::string> m_WalkWarnings;
};

} // namespace GameEngine
