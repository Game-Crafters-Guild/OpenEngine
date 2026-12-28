#include "Engine/Build/AssetCollector.h"
#include "Animation/RetargetMap.h"
#include "AssetCore/EditorOnlyAssetPath.h"
#include "AssetCore/GUID.h"
#include "AssetCore/PathNormalization.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AuthoredLodImport.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAssetSettings.h"
#include "Assets/ModelMaterialSlotTable.h"
#include "Assets/Packages/PackageResolver.h"
#include "Assets/Parsers/ParserExtractionHelpers.h"
#include "Assets/Parsers/SceneAssetParser.h"
#include "Assets/Parsers/UILayoutAssetParser.h"
#include "Assets/ReferencesFoundByPath.h"
#include "Assets/RenderPipelineAsset.h"
#include "Assets/RuntimeHumanoidProfile.h"
#include "CBTTerrainECS/Systems/RegisterCBTSystems.h"
#include "Engine/GameUI/GameUIHost.h"
#include "Engine/Rendering/AuthoredRetargetMaps.h"
#include "Engine/Rendering/Pipeline/Nodes/EngineNodeTypes.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Engine/Rendering/TextureService.h"
#include "Ocean/Systems/RegisterOceanSystems.h"
#include "TerrainECS/Systems/RegisterTerrainSystems.h"
#include "TerrainGrass/RegisterTerrainGrass.h"
#include "Engine/UI/FontResolver.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "UI/Assets/CssFontFamilies.h"
#include "UI/ControlAssetPaths.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"

#include <algorithm>
#include <unordered_set>

namespace GameEngine {

// --- AssetManifest ---

const AssetManifestEntry* AssetManifest::FindByGuid(const GUID& guid) const
{
    for (const auto& e : entries)
        if (e.guid == guid)
            return &e;
    return nullptr;
}

bool AssetManifest::ContainsGuid(const GUID& guid) const
{
    return FindByGuid(guid) != nullptr;
}

namespace
{

// The canonical path of an asset relative to `sourceRoot`; empty for an asset of another mount.
std::string SourceRelativePath(const AssetRegistry& registry, const std::filesystem::path& sourceRoot, const GUID& guid)
{
    AssetMetadata meta;
    if (!registry.TryGetAssetMetadata(guid, meta) || meta.Path.empty())
        return {};
    if (meta.Path.OnDisk().is_relative())
        return AssetPaths::CanonicalizeStorePath(PathToUtf8(meta.Path));
    std::string relative;
    if (!AssetPaths::TryMakeCanonicalRelativePath(sourceRoot, meta.Path, relative))
        return {};
    return relative;
}

// The path a ship error shows for `guid`: relative to `sourceRoot`, else the mount path.
std::string DisplayPath(const AssetRegistry& registry, const std::filesystem::path& sourceRoot, const GUID& guid)
{
    AssetMetadata meta;
    if (!registry.TryGetAssetMetadata(guid, meta) || meta.Path.empty())
        return guid.ToString();
    const std::filesystem::path file = meta.Path.OnDisk().is_absolute() ? meta.Path.OnDisk() : sourceRoot / meta.Path;
    std::string relative = ShipRules::SpelledRelativePath(sourceRoot, file);
    return relative.empty() ? PathToUtf8(meta.Path) : relative;
}

using Engine::Renderer::AuthoredRetargetMaps;

// The registered retarget maps, read from their files. Adds a line to `outWarnings` for a map that no character can
// use.
AuthoredRetargetMaps ReadRetargetMaps(const AssetRegistry& registry, const std::filesystem::path& sourceRoot,
                                      std::vector<std::string>& outWarnings)
{
    std::vector<AuthoredRetargetMaps::Map> maps;
    for (AuthoredRetargetMaps::MapFile& file : AuthoredRetargetMaps::ListFiles(registry))
    {
        Animation::RetargetMap map(file.Guid, file.File);
        if (map.Load() && !map.IsBroken())
            maps.push_back({file.Guid, std::move(file.File), map.SourceModelRef(), map.TargetModelRef()});
        else
            outWarnings.push_back("Retarget map '" + DisplayPath(registry, sourceRoot, file.Guid) +
                                  "' does not ship: it does not load or does not name its two models. Correct it, or "
                                  "delete it.");
    }
    return AuthoredRetargetMaps(registry, std::move(maps));
}

} // namespace

// --- AssetCollector ---

AssetCollector::AssetCollector(AssetManager& assetManager)
    : m_AssetManager(assetManager)
{
    // Cache roots once to avoid allocating GetRegisteredSources() per asset.
    m_ProjectAssetRoot = m_AssetManager.GetRegistry().GetAssetRoot();
    for (const auto& source : m_AssetManager.GetRegistry().GetRegisteredSources())
        m_SourceRoots.push_back({source.Alias, source.Root});
}

AssetCollector::~AssetCollector() = default;

const std::vector<std::string>& AssetCollector::WalkWarnings() const
{
    return m_WalkWarnings;
}

std::filesystem::path AssetCollector::PackageAssetOutputPath(std::string_view alias,
                                                             const std::filesystem::path& relPath)
{
    return std::filesystem::path("Packages") / alias / "Assets" / relPath.lexically_normal();
}

// C++/C# source and project/build files are registered asset types but must
// never ship in a redistributable game bundle (source/IP leak + bloat). Shader
// sources (.glsl/.frag/.vert/.comp) ARE runtime content and stay.
//
// Pass source-root-RELATIVE paths where available: the Editor/ convention below
// scopes to segments under the asset root, and an absolute path whose ancestry
// happens to contain an Editor/ directory above the root would deny wrongly.
// Returns why `path` never ships, or empty when it can ship.
static std::string DescribeUnshippableContent(const std::filesystem::path& path)
{
    const std::string name = PathToUtf8(path.filename());
    if (!name.empty() && name[0] == '.') // .DS_Store and other dotfiles
        return "a hidden file";

    const std::string ext = LowerCaseExtension(path);
    static const FastHashSet<std::string> kDenied = {
        ".cs", ".csproj", ".sln", ".cpp", ".cc", ".cxx", ".c",
        ".h", ".hpp", ".hxx", ".hh", ".meta"};
    if (kDenied.contains(ext))
        return "a source or project file";

    // obj/ and bin/ build-output directories, any segment.
    for (const auto& seg : path)
    {
        const std::string s = PathToUtf8(seg);
        if (s == "obj" || s == "bin")
            return "in a build-output folder";
    }

    // Editor-only content is mounted in the editor and never staged into a
    // build; the folder convention is shared with package code discovery.
    if (IsEditorOnlyAssetPath(path))
        return "in an Editor folder";
    return {};
}

bool AssetCollector::IsShippableContent(const std::filesystem::path& path)
{
    return DescribeUnshippableContent(path).empty();
}

bool AssetCollector::TryAddAsset(const GUID& guid, AssetManifest& manifest)
{
    if (guid.IsNull() || IsCollected(guid, manifest))
        return false;

    auto& registry = m_AssetManager.GetRegistry();
    AssetMetadata meta;
    if (!registry.TryGetAssetMetadata(guid, meta))
    {
        // Typically an asset whose mount is absent (disabled/unresolved package).
        // Recorded for build validation to attribute and fail loudly on.
        Logger::Log::Warning("AssetCollector: Could not find metadata for GUID {}", guid.ToString());
        manifest.unresolvedDependencies.push_back(guid);
        return false;
    }

    // Skip assets without a valid source path.
    if (meta.Path.empty())
        return false;

    namespace fs = std::filesystem;

    // The mount-relative path keys the output layout below and is the scope of the shippable check.
    // Package-owned assets stage under Packages/<alias>/Assets/, so same-relative-path assets from
    // different mounts can never collide in the staged output.
    std::string ownerAlias;
    const fs::path relPath = MountRelativePath(meta, ownerAlias);

    // Don't ship source/build files or Editor/-convention folders.
    if (!IsShippableContent(relPath))
        return false;

    AssetManifestEntry entry;
    entry.guid = registry.ResolveGuid(guid);
    entry.type = meta.Type;

    // Ensure sourcePath is absolute for CopyAssets to find the file.
    entry.sourcePath = meta.Path.OnDisk().is_absolute()
        ? meta.Path.OnDisk()
        : (m_ProjectAssetRoot / meta.Path).lexically_normal();
    // Project and editor assets keep the flat Assets/ layout; package assets get
    // their alias-scoped subtree (see PackageAssetOutputPath).
    const bool isPackageAlias =
        ownerAlias != kAssetSourceAliasProject && ownerAlias != kAssetSourceAliasEditor;
    entry.outputPath = isPackageAlias ? PackageAssetOutputPath(ownerAlias, relPath)
                                      : fs::path("Assets") / relPath.lexically_normal();
    entry.sourceAlias = std::move(ownerAlias);

    manifest.entries.push_back(std::move(entry));
    return true;
}

bool AssetCollector::IsCollected(const GUID& guid, const AssetManifest& manifest) const
{
    return manifest.ContainsGuid(m_AssetManager.GetRegistry().ResolveGuid(guid));
}

std::filesystem::path AssetCollector::MountRelativePath(const AssetMetadata& meta, std::string& outAlias) const
{
    // Relative metadata paths are project-source records already. The deepest matching root wins so an asset
    // under a nested root relativizes against its own mount, and the shippable check sees only the segments
    // under that root, not the root's own ancestry.
    namespace fs = std::filesystem;
    fs::path relPath = meta.Path;
    outAlias = std::string(kAssetSourceAliasProject);
    if (meta.Path.OnDisk().is_absolute())
    {
        size_t bestRootLen = 0;
        for (const auto& source : m_SourceRoots)
        {
            if (source.Root.empty())
                continue;
            std::error_code ec;
            fs::path candidate = fs::relative(meta.Path, source.Root, ec);
            if (ec || candidate.empty() || *candidate.begin() == "..")
                continue;
            const size_t rootLen = PathToUtf8(source.Root).size();
            if (rootLen > bestRootLen)
            {
                bestRootLen = rootLen;
                relPath = std::move(candidate);
                outAlias = source.Alias;
            }
        }
        if (relPath.is_absolute())
            relPath = meta.Path.OnDisk().filename();
    }
    return relPath;
}

std::string AssetCollector::DescribeUnreadable(const std::filesystem::path& path, std::string_view usedBy)
{
    // A plain Windows path of 260 characters or more finds nothing, also when the file is there.
    std::error_code existsError;
    if (!std::filesystem::exists(FileSystem::ExtendedLengthPath(path), existsError) && !existsError)
        return "The export ships " + PathToUtf8(path) + ", but the file is gone" +
               (usedBy.empty() ? std::string{} : " (a shipped asset uses it: " + std::string(usedBy) + ")") +
               ". Restore it, or remove what uses it, then export again.";
    return "The export could not read " + PathToUtf8(path) +
           ". Close the program that locks it or make it readable, then export again.";
}

const std::vector<DepEdge>& AssetCollector::FreshEdges(const GUID& guid)
{
    if (const std::vector<DepEdge>* fresh = m_FreshEdges.Find(guid))
        return *fresh;
    AssetRegistry& registry = m_AssetManager.GetRegistry();
    std::vector<DepEdge> edges = registry.RefreshDependencyEdges(guid);
    for (DepEdge& edge : edges)
        edge.Target = registry.ResolveGuid(edge.Target);
    return m_FreshEdges.InsertOrAssign(guid, std::move(edges));
}

void AssetCollector::WalkDependencies(const GUID& root, AssetManifest& manifest, EdgeRefresh refresh)
{
    // BFS transitive dependency walk with cycle detection.
    // The visited set replaces manifest.ContainsGuid() for O(1) duplicate checks
    // instead of O(n) linear scan per asset.
    std::vector<GUID> queue;
    FastHashSet<GUID> visited;
    visited.reserve(512);
    // The asset whose edge first reached each node, for the chain that a ship error names.
    FlatMap<GUID, GUID> reachedFrom;

    queue.push_back(root);
    visited.insert(root);

    // A parser resolves a reference by the runtime's rule, which reads the mounts of this manager.
    AssetManager::ScopedThreadAssetManager currentManager(&m_AssetManager);
    auto& registry = m_AssetManager.GetRegistry();

    while (!queue.empty())
    {
        GUID current = queue.back();
        queue.pop_back();

        if (current != root && IsNeverShipped(current))
        {
            const std::vector<std::string> chain = ChainTo(reachedFrom, current);
            m_ShipErrors.push_back(ShipRules::DescribeNever(chain.back(), m_ShipRules.Resolve(SourceRelativePath(
                                                                              registry, m_ProjectAssetRoot, current))) +
                                   ", but a shipped asset uses it: " + Join(chain, " -> ") +
                                   ". Remove the reference, or change the rule.");
            continue;
        }
        const bool added = TryAddAsset(current, manifest);
        // The export reads the files it ships: this walk for their edges, later steps for their components,
        // fonts and pass states, the copy for their bytes. A file that it cannot open stops the export here.
        if (added && !SharedFileReader(manifest.entries.back().sourcePath).IsOpen())
        {
            const std::vector<std::string> chain = ChainTo(reachedFrom, current);
            m_ShipErrors.push_back(DescribeUnreadable(manifest.entries.back().sourcePath,
                                                      chain.size() > 1 ? Join(chain, " -> ") : std::string{}));
            continue;
        }

        // A cached edge set can be stale: a root (a built scene or pipeline) may be new, and a style sheet or
        // shader source resolves @import and #include through the thread's manager, which the cache does not
        // record. These re-extract now; other nodes rely on the modified-file invalidation.
        AssetMetadata meta;
        const bool haveMeta = registry.TryGetAssetMetadata(current, meta);
        const bool reextract =
            current == root || (haveMeta && (meta.Type == AssetType::UIStyle || meta.Type == AssetType::Shader));
        const bool sceneOrPrefab = haveMeta && (meta.Type == AssetType::Scene || meta.Type == AssetType::Prefab);
        Vector<GUID> deps;
        // A scene or prefab is read from its file once per collection, and its entry keeps the edges for the
        // texture cook. An Always walk reads every node so: the cache misses a reference by path when the file came
        // after the last read of the node.
        if (sceneOrPrefab || refresh == EdgeRefresh::EveryNode)
        {
            const std::vector<DepEdge>& edges = FreshEdges(current);
            if (added && sceneOrPrefab)
                manifest.entries.back().dependencyEdges = edges;
            for (const DepEdge& edge : edges)
                if (!edge.Target.IsNull())
                    deps.push_back(edge.Target);
        }
        else
        {
            deps = reextract ? registry.RefreshDependencies(current) : registry.GetDependencies(current);
        }
        // A family name is no edge: the faces it stands for depend on the fonts registered at this export.
        if (haveMeta && (meta.Type == AssetType::UIStyle || meta.Type == AssetType::UILayout))
            AddNamedFontFaces(meta, deps);
        if (haveMeta && meta.Type == AssetType::Material)
            AddTexturesFoundByPath(meta, deps);

        // A model's slot table, its LOD models and its edited rig file are keys in the asset database, so the walk
        // reads the keys and not the model file. A rig file that is not in the project stops the export.
        if (haveMeta && meta.Type == AssetType::Model)
        {
            for (const ModelMaterialSlotAssignment& assignment : LoadModelMaterialSlots(registry, meta.Path))
                deps.push_back(assignment.Material);
            for (uint32 slot = 1u; slot <= kMaxLodSlots; ++slot)
            {
                const GUID lodModel = LoadLodSlotRef(registry, meta.Path, slot);
                if (lodModel.IsNull())
                    break; // as the model load, which ends the chain at an empty slot
                deps.push_back(lodModel);
            }

            const ModelAssetSettings settings = ModelAssetSettings::Load(registry, meta.Path);
            AssetMetadata rigFile;
            std::error_code fileError;
            const bool rigFileFound =
                !settings.EditedHumanoidRig.IsNull() &&
                registry.TryGetAssetMetadata(settings.EditedHumanoidRig, rigFile) &&
                std::filesystem::is_regular_file(m_AssetManager.ResolveAssetPath(rigFile.Path), fileError);
            if (rigFileFound)
            {
                deps.push_back(settings.EditedHumanoidRig);
            }
            else if (!settings.EditedHumanoidRig.IsNull())
            {
                std::vector<std::string> chain = ChainTo(reachedFrom, current);
                chain.push_back(settings.EditedHumanoidRigPath.empty() ? settings.EditedHumanoidRig.ToString()
                                                                       : settings.EditedHumanoidRigPath);
                m_ShipErrors.push_back(Join(chain, " -> ") +
                                       ": the model names an edited rig file that is not in the project. Restore "
                                       "the file, or click Use automatic rig on the model's Rig tab.");
            }
        }

        // A shipped file that did not parse has edges that nobody knows, so what it names may not ship.
        if (added && haveMeta)
        {
            if (const std::string parseError = registry.GetDependencyParseError(current); !parseError.empty())
            {
                std::string warning = "The export ships " + DisplayPath(registry, m_ProjectAssetRoot, current) +
                                      ", but the file does not parse, so the files it names may not ship: " +
                                      parseError + ". Fix the file, then export again.";
                Logger::Log::Warning("AssetCollector: {}", warning);
                m_WalkWarnings.push_back(std::move(warning));
            }
        }

        // Loud per-asset trace: which assets contributed edges to the shipped
        // manifest is exactly what a "package X never referenced" build report
        // needs to be debuggable.
        Logger::Log::Info("AssetCollector: '{}' -> {} dependency edge(s){}",
                          haveMeta ? PathToUtf8(meta.Path) : current.ToString(),
                          deps.size(),
                          (sceneOrPrefab || refresh == EdgeRefresh::EveryNode || reextract) ? " (re-extracted)" : "");

        for (const GUID& dep : deps)
        {
            if (!dep.IsNull() && visited.insert(dep).second)
            {
                reachedFrom.InsertOrAssign(dep, current);
                queue.push_back(dep);
            }
        }
    }
}

const std::vector<std::string>& AssetCollector::NamedFontFamilies(const AssetMetadata& meta)
{
    if (const std::vector<std::string>* known = m_NamedFontFamilies.Find(meta.Guid))
        return *known;
    const std::filesystem::path path =
        meta.Path.OnDisk().is_absolute() ? meta.Path.OnDisk() : (m_ProjectAssetRoot / meta.Path).lexically_normal();
    const std::string body = ParserExtraction::ReadFileBody(path);
    std::vector<std::string> families;
    if (meta.Type == AssetType::UIStyle)
    {
        families = UI::FindNamedFontFamilies(body);
    }
    else
    {
        for (const std::string& style : UILayoutAssetParser::FindInlineStyles(body))
            for (std::string& family : UI::FindNamedFontFamiliesInInlineStyle(style))
                families.push_back(std::move(family));
    }
    return m_NamedFontFamilies.InsertOrAssign(meta.Guid, std::move(families));
}

void AssetCollector::AddNamedFontFaces(const AssetMetadata& meta, std::vector<GUID>& deps)
{
    const std::vector<std::string>& families = NamedFontFamilies(meta);
    if (families.empty())
        return;

    auto& registry = m_AssetManager.GetRegistry();
    if (!m_FontFamilies)
    {
        m_FontFamilies = std::make_unique<Engine::UI::FontFamilyIndex>(registry);
        m_FontFamilies->Rebuild();
    }
    for (const std::string& family : families)
    {
        const std::vector<GUID> faces = m_FontFamilies->FindFamilyFaces(family);
        bool faceShips = false;
        for (const GUID& face : faces)
        {
            // A face under a Never rule or outside shippable content leaves the family, as a shadowed face does.
            AssetMetadata faceMeta;
            std::string faceAlias;
            if (!registry.TryGetAssetMetadata(face, faceMeta) || IsShadowedFace(faceMeta) || IsNeverShipped(face) ||
                !IsShippableContent(MountRelativePath(faceMeta, faceAlias)))
                continue;
            deps.push_back(face);
            faceShips = true;
        }
        if (faceShips)
            continue;
        // A sheet of the project is named by its path there; a sheet of another mount by "<mount>/<path in it>".
        std::string file = DisplayPath(registry, m_ProjectAssetRoot, meta.Guid);
        std::string sheetAlias;
        const std::filesystem::path inMount = MountRelativePath(meta, sheetAlias);
        if (sheetAlias != kAssetSourceAliasProject)
        {
            const std::string spelled = ShipRules::SpelledRelativePath(registry.GetSourceRoot(sheetAlias), meta.Path);
            file = sheetAlias + "/" + (spelled.empty() ? PathToUtf8(inMount) : spelled);
        }
        if (!m_WarnedFontFamilies.Insert(Engine::UI::FontFamilyIndex::NormalizeKey(family) + '\n' + file))
            continue;
        std::string warning =
            faces.empty()
                ? "Font family '" + family + "' that " + file +
                      " names has no font file, so the export ships no face for it. Add a font file named '" + family +
                      "-Regular.ttf' (the family is the file name before the first '-'), or change the family."
                : "Font family '" + family + "' that " + file +
                      " names has font files, but each is kept out of the export by a Never rule or is not shippable "
                      "content, so the export ships no face for it. Change the rule, move a font file that is not "
                      "shippable content (one under an Editor folder, for example), or change the family.";
        Logger::Log::Warning("AssetCollector: {}", warning);
        m_WalkWarnings.push_back(std::move(warning));
    }
}

void AssetCollector::AddTexturesFoundByPath(const AssetMetadata& meta, std::vector<GUID>& deps)
{
    // The texture stands in for the GUID of its entry, so the export neither reports nor counts that GUID as missing.
    const auto standIn = [&deps](const std::vector<std::pair<GUID, GUID>>& found)
    {
        for (const auto& [authored, texture] : found)
        {
            std::erase(deps, authored);
            deps.push_back(texture);
        }
    };
    if (const std::vector<std::pair<GUID, GUID>>* known = m_TexturesFoundByPath.Find(meta.Guid))
    {
        standIn(*known);
        return;
    }
    std::vector<std::pair<GUID, GUID>>& found = m_TexturesFoundByPath.GetOrInsert(meta.Guid);
    AssetRegistry& registry = m_AssetManager.GetRegistry();
    // The renderer reads the path of an entry only when its GUID names no asset, and the edges hold those GUIDs.
    const auto namesNoAsset = [&registry](const GUID& dep)
    {
        AssetMetadata target;
        return !registry.TryGetAssetMetadata(registry.ResolveGuid(dep), target) || target.Path.empty();
    };
    if (std::ranges::none_of(deps, namesNoAsset))
        return;
    // The edges hold the GUID of an entry alone, so the walk reads the GUID and the path from the file. As the texture
    // cook, without a manager, so that the load registers and rewrites nothing.
    const std::filesystem::path file = m_AssetManager.ResolveAssetPath(meta.Path);
    MaterialAsset material(meta.Guid, file);
    material.SetSourceRoot(registry.GetSourceRootOf(file));
    ByteBuffer bytes;
    {
        AssetManager::ScopedThreadAssetManager readOnlyParse(nullptr);
        if (!ReadFileBytesShared(file, bytes) || !material.LoadFromData(bytes))
            return;
    }
    const MaterialDocument& document = material.GetDocument();
    for (const auto& [slot, path] : document.texturePaths)
    {
        const auto reference = document.textures.find(slot);
        if (reference == document.textures.end())
            continue;
        // The renderer's rule, and its test for a texture that the path gave (TextureService::ResolveTextureRefGuid).
        const GUID texture = Engine::Renderer::TextureService::ResolveTextureRefGuid(registry, reference->second, path);
        const GUID authored(reference->second);
        if (texture.IsNull() || texture == authored || texture == registry.ResolveGuid(authored))
            continue;
        found.emplace_back(authored, texture);
        std::string warning = DescribeReferenceFoundByPath(DisplayPath(registry, m_ProjectAssetRoot, meta.Guid),
                                                           DisplayPath(registry, m_ProjectAssetRoot, texture), 0,
                                                           AdviceForReferenceFoundByPath(AssetType::Material));
        Logger::Log::Warning("AssetCollector: {}", warning);
        m_WalkWarnings.push_back(std::move(warning));
    }
    standIn(found);
}

bool AssetCollector::IsShadowedFace(const AssetMetadata& face) const
{
    // A project-relative path is the project's own copy, which the mounts resolve first.
    if (!face.Path.OnDisk().is_absolute())
        return false;
    for (const SourceRootEntry& source : m_SourceRoots)
    {
        if (source.Alias != kAssetSourceAliasProject && source.Alias != kAssetSourceAliasEditor)
            continue;
        std::string relative;
        if (!AssetPaths::TryMakeCanonicalRelativePath(source.Root, face.Path, relative))
            continue;
        const std::filesystem::path resolved = m_AssetManager.ResolveAssetPath(PathFromUtf8(relative));
        std::error_code ec;
        const bool sameFile = std::filesystem::equivalent(resolved, face.Path, ec);
        return !resolved.empty() && !ec && !sameFile;
    }
    return false;
}

// The error when the scenes and the Always rules collect nothing. It names each listed scene that never ships,
// with the reason. With `hasAlwaysRule` true, it does not ask for an Always rule.
static std::string DescribeNothingToExport(const std::vector<std::string>& scenePaths, bool hasAlwaysRule,
                                           AssetRegistry& registry)
{
    std::string message = "Nothing to export. ";
    if (scenePaths.empty())
    {
        message += "The build's scene list is empty.";
    }
    else
    {
        std::vector<std::string> neverShips;
        for (const std::string& scenePath : scenePaths)
        {
            if (const std::string reason = DescribeUnshippableContent(PathFromUtf8(scenePath)); !reason.empty())
                neverShips.push_back(scenePath + " (" + reason + ")");
        }
        message += "The build's scene list: " + Join(scenePaths, ", ") + ".";
        if (!neverShips.empty())
            message += " Never ships: " + Join(neverShips, ", ") +
                       ". Keep the listed scenes out of Editor, obj and bin folders.";
    }
    if (hasAlwaysRule)
        message += " The assets set to Always ship give nothing that can ship. Add a scene of the project to the "
                   "build's scene list.";
    else
        message += " No asset is set to Always ship. Add a scene of the project to the build's scene list, or set a "
                   "folder of the assets that the game loads by path to Always ship: select the folder and set Ship "
                   "in builds in the Inspector.";
    // The export does not wait for the startup scan, so an asset set to Always ship can be unknown because the scan
    // still runs.
    if (registry.IsStartupScanRunning(kAssetSourceAliasProject))
        message += "\nThe project's asset scan is still running, so the registry may not hold every asset yet. "
                   "Wait for the scan to end, then export again.";
    return message;
}

bool AssetCollector::CollectGameContent(const std::vector<std::string>& scenePaths,
                                        const std::string& renderPipelinePath,
                                        const std::filesystem::path& projectAssetRoot, AssetManifest& outManifest,
                                        std::vector<std::string>& outWarnings, std::string& outError)
{
    m_ShipErrors.clear();
    m_ShipRules = LoadShipRules(m_AssetManager.GetRegistry(), kAssetSourceAliasProject, projectAssetRoot,
                                m_ProjectAssetRoot, m_ShipErrors);
    if (!m_ShipErrors.empty())
    {
        outError = Join(m_ShipErrors, "\n");
        return false;
    }

    std::vector<std::string> shippedScenes;
    for (const std::string& scenePath : scenePaths)
    {
        const ShipRules::Resolved resolved = m_ShipRules.Resolve(scenePath);
        if (resolved.Rule != ShipRule::Never)
            shippedScenes.push_back(scenePath);
        else
            m_ShipErrors.push_back(ShipRules::DescribeNever(scenePath, resolved) +
                                   ", but it is in the build's scene list. Remove it from the list, or change the rule.");
    }
    outManifest = CollectFromScenes(shippedScenes);
    CollectAlwaysShipped(outManifest, outWarnings);
    CollectRetargetMaps(outManifest, outWarnings);
    if (!m_ShipErrors.empty())
    {
        outError = Join(m_ShipErrors, "\n");
        return false;
    }

    if (outManifest.entries.empty())
    {
        outError = DescribeNothingToExport(scenePaths, m_ShipRules.HasAlwaysRule(), m_AssetManager.GetRegistry());
        return false;
    }

    // The render pipeline that game.config names ships in the manifest: the Player resolves it by path
    // through the .assetmanifest. A packaged game has no stand-in pipeline, so a windowed Player does not start when
    // the pipeline is not in the package or does not compile.
    if (CollectRenderPipeline(renderPipelinePath, outManifest) && !renderPipelinePath.empty())
    {
        const std::filesystem::path source = m_AssetManager.ResolveAssetPath(PathFromUtf8(renderPipelinePath));
        if (std::string error =
                RenderPipelineShipError(source, renderPipelinePath, m_PipelineShaderSource, &outWarnings);
            !error.empty())
            m_ShipErrors.push_back(std::move(error));
    }

    if (!CollectRuntimeHumanoidProfile(outManifest))
    {
        outError = "Runtime humanoid profile is missing or conflicts with project content; see the asset collection log";
        return false;
    }
    if (!CollectDefaultUIFont(outManifest))
    {
        outError = "Default game UI font is missing; see the asset collection log";
        return false;
    }
    for (const std::string& missing : CollectUIControlAssets(outManifest))
        outWarnings.push_back("UI control asset not found; the control draws unstyled: " + missing);
    outWarnings.insert(outWarnings.end(), m_WalkWarnings.begin(), m_WalkWarnings.end());
    // The walks add no Never asset, so a Never entry here is an engine default.
    m_ShipRules.ReportNeverEntries(outManifest, projectAssetRoot,
                                   "every game ships it as an engine default (the render pipeline, the runtime "
                                   "humanoid profile, the default UI font or the UI control assets). Change the rule.",
                                   m_ShipErrors);
    if (!m_ShipErrors.empty())
    {
        outError = Join(m_ShipErrors, "\n");
        return false;
    }
    return true;
}

ShipRules AssetCollector::LoadShipRules(const AssetRegistry& registry, std::string_view sourceAlias,
                                        const std::filesystem::path& ruleRoot, const std::filesystem::path& sourceRoot,
                                        std::vector<std::string>& outErrors)
{
    ShipRules rules = ShipRules::LoadForExport(registry, sourceAlias, sourceRoot, outErrors);
    // The rules have keys relative to the registry's root, and the export collects under ruleRoot.
    std::error_code rootError;
    if (!rules.IsEmpty() && !std::filesystem::equivalent(ruleRoot, sourceRoot, rootError))
        outErrors.push_back("The export reads folder rules under " + PathToUtf8(ruleRoot) +
                            ", but the asset registry's root is " + PathToUtf8(sourceRoot) +
                            ", so no rule can apply. Open the project again and export again.");
    return rules;
}

std::vector<GUID> AssetCollector::FindAlwaysShipped(const AssetRegistry& registry, std::string_view sourceAlias,
                                                    const ShipRules& rules, const std::filesystem::path& sourceRoot,
                                                    std::vector<std::string>& outWarnings)
{
    if (rules.IsEmpty())
        return {};
    // Sorted by path, so the manifest order does not depend on the registry's order.
    std::vector<std::pair<std::string, GUID>> roots;
    std::vector<std::string> keptOut;
    for (const GUID& guid : registry.GetAssetsForSource(sourceAlias))
    {
        std::string relative = SourceRelativePath(registry, sourceRoot, guid);
        if (relative.empty() || !IsShippableContent(PathFromUtf8(relative)))
            continue;
        const ShipRules::Resolved resolved = rules.Resolve(relative);
        if (resolved.Rule == ShipRule::Always)
        {
            roots.emplace_back(std::move(relative), guid);
            continue;
        }
        // An own Never inside an Always folder: the folder would ship it, so the build says it does not.
        const ShipRules::Resolved inherited = rules.ResolveInherited(relative);
        if (resolved.From == ShipRules::Source::Asset && resolved.Rule == ShipRule::Never &&
            inherited.Rule == ShipRule::Always)
            keptOut.push_back(ShipRules::DescribeNever(DisplayPath(registry, sourceRoot, guid), resolved) +
                              ", so it does not ship, although " + ShipRules::DescribeFolder(inherited) + " is Always.");
    }
    std::sort(keptOut.begin(), keptOut.end());
    outWarnings.insert(outWarnings.end(), keptOut.begin(), keptOut.end());
    std::sort(roots.begin(), roots.end());
    std::vector<GUID> guids;
    guids.reserve(roots.size());
    for (const auto& [relative, guid] : roots)
        guids.push_back(guid);
    return guids;
}

void AssetCollector::CollectAlwaysShipped(AssetManifest& manifest, std::vector<std::string>& outWarnings)
{
    if (m_ShipRules.IsEmpty())
        return;
    const std::vector<GUID> roots = FindAlwaysShipped(m_AssetManager.GetRegistry(), kAssetSourceAliasProject,
                                                      m_ShipRules, m_ProjectAssetRoot, outWarnings);
    const size_t before = manifest.entries.size();
    for (const GUID& guid : roots)
        WalkDependencies(guid, manifest, EdgeRefresh::EveryNode);
    Logger::Log::Info("AssetCollector: {} asset(s) set to Always ship add {} asset(s)", roots.size(),
                      manifest.entries.size() - before);
}

void AssetCollector::CollectRetargetMaps(AssetManifest& manifest, std::vector<std::string>& outWarnings)
{
    // The collection does not know which character plays which clip, so a map ships when its two models ship.
    const AssetRegistry& registry = m_AssetManager.GetRegistry();
    FastHashSet<GUID> shipped;
    shipped.reserve(manifest.entries.size());
    for (const AssetManifestEntry& entry : manifest.entries)
        shipped.insert(registry.ResolveGuid(entry.guid));

    const AuthoredRetargetMaps maps = ReadRetargetMaps(registry, m_ProjectAssetRoot, outWarnings);
    for (const AuthoredRetargetMaps::SamePair& same : maps.SamePairs())
        // A second map that ships already is named by a component of a shipped scene.
        if (shipped.contains(same.Used.Source) && shipped.contains(same.Used.Target) &&
            !shipped.contains(registry.ResolveGuid(same.Unused.Guid)))
            outWarnings.push_back("Retarget map '" + DisplayPath(registry, m_ProjectAssetRoot, same.Unused.Guid) +
                                  "' does not ship: '" + DisplayPath(registry, m_ProjectAssetRoot, same.Used.Guid) +
                                  "' names the same two models, and a character with no map of its own uses that one. "
                                  "Delete the first one, or name it in a HumanoidRetargeterComponent of a shipped "
                                  "scene.");

    for (const AuthoredRetargetMaps::Map& map : maps.Maps())
    {
        if (!shipped.contains(map.Target))
            continue;
        const std::string mapName = DisplayPath(registry, m_ProjectAssetRoot, map.Guid);
        const std::string target = DisplayPath(registry, m_ProjectAssetRoot, map.Target);
        const std::string source = DisplayPath(registry, m_ProjectAssetRoot, map.Source);
        const std::string clipOfSource =
            "A character of '" + target + "' that plays a clip of '" + source + "' ";
        if (!shipped.contains(map.Source))
        {
            // The game reads the source rig from the source model, so with no source model there is no retarget.
            outWarnings.push_back("Retarget map '" + mapName + "' does not ship: its source model '" + source +
                                  "' is not in the export. " + clipOfSource +
                                  "plays it with no retarget. Add the source model to a shipped scene.");
        }
        else if (IsNeverShipped(map.Guid))
        {
            // No asset names the map, so its Never rule is no error.
            const ShipRules::Resolved rule =
                m_ShipRules.Resolve(SourceRelativePath(registry, m_ProjectAssetRoot, map.Guid));
            outWarnings.push_back("Retarget map '" + mapName + "' does not ship: " +
                                  ShipRules::DescribeNever(mapName, rule) + ". " + clipOfSource +
                                  "uses a map that the engine builds.");
        }
        else
        {
            WalkDependencies(map.Guid, manifest);
        }
    }
}

std::vector<std::string> AssetCollector::ChainTo(const FlatMap<GUID, GUID>& reachedFrom, const GUID& node)
{
    const AssetRegistry& registry = m_AssetManager.GetRegistry();
    std::vector<std::string> chain{DisplayPath(registry, m_ProjectAssetRoot, node)};
    for (const GUID* from = reachedFrom.Find(node); from != nullptr; from = reachedFrom.Find(*from))
        chain.push_back(DisplayPath(registry, m_ProjectAssetRoot, *from));
    std::reverse(chain.begin(), chain.end());
    return chain;
}

bool AssetCollector::IsNeverShipped(const GUID& guid)
{
    if (m_ShipRules.IsEmpty())
        return false;
    const std::string relative = SourceRelativePath(m_AssetManager.GetRegistry(), m_ProjectAssetRoot, guid);
    return !relative.empty() && m_ShipRules.Resolve(relative).Rule == ShipRule::Never;
}

AssetManifest AssetCollector::CollectFromScenes(const std::vector<std::string>& scenePaths)
{
    AssetManifest manifest;
    auto& registry = m_AssetManager.GetRegistry();
    // A new manifest is a new collection: each file is read again, so an edit since the last collection is seen.
    m_FreshEdges.Clear();
    m_NamedFontFamilies.Clear();
    m_TexturesFoundByPath.Clear();
    m_FontFamilies.reset();
    m_WarnedFontFamilies.Clear();
    m_WalkWarnings.clear();

    // Resolve scene paths to GUIDs and walk their dependencies. A listed scene that the registry does not hold
    // stops the export: the game would start without it.
    std::vector<std::string> notFound;
    for (const auto& scenePath : scenePaths)
    {
        AssetMetadata sceneMeta;
        if (registry.TryGetAssetMetadata(PathFromUtf8(scenePath), sceneMeta))
        {
            Logger::Log::Info("AssetCollector: Walking dependencies for scene '{}'", scenePath);
            WalkDependencies(sceneMeta.Guid, manifest);
        }
        else
        {
            notFound.push_back(scenePath);
        }
    }
    if (!notFound.empty())
    {
        std::string error = "The build's scene list names scenes that are not in the project: " +
                            Join(notFound, ", ") + ". Restore them, or remove them from the list, then export again.";
        // The export does not wait for the startup scan, so a listed scene can also be missing because the scan
        // still runs.
        if (registry.IsStartupScanRunning(kAssetSourceAliasProject))
            error += "\nThe project's asset scan is still running, so the registry may not hold a listed scene yet. "
                     "Wait for the scan to end, then export again.";
        m_ShipErrors.push_back(std::move(error));
    }

    Logger::Log::Info("AssetCollector: Collected {} assets from {} scene(s)",
                      manifest.entries.size(), scenePaths.size());
    return manifest;
}

bool AssetCollector::CollectRuntimeHumanoidProfile(AssetManifest& manifest)
{
    const auto guid = m_AssetManager.GetRegistry().ResolveGuid(ResolveRuntimeHumanoidProfile(m_AssetManager));
    if (guid.IsNull())
        return false;
    const auto* existing = manifest.FindByGuid(guid);
    AssetManifest pending;
    if (!existing && !TryAddAsset(guid, pending))
        return false;
    const auto& profile = existing ? *existing : pending.entries.front();
    const auto key = AssetPaths::FoldStorePathKey(PathToUtf8(profile.outputPath));
    for (const auto& entry : manifest.entries)
    {
        if (entry.guid != guid && AssetPaths::FoldStorePathKey(PathToUtf8(entry.outputPath)) == key)
        {
            Logger::Log::Error("AssetCollector: runtime humanoid profile conflicts with '{}' at '{}'; "
                               "move the project-authored profile to a distinct asset path",
                               PathToUtf8(entry.sourcePath), PathToUtf8(profile.outputPath));
            return false;
        }
    }
    if (!existing)
        manifest.entries.push_back(std::move(pending.entries.front()));
    return true;
}

bool AssetCollector::CollectDefaultUIFont(AssetManifest& manifest)
{
    const std::filesystem::path source = m_AssetManager.ResolveAssetPath(GameUIHost::kDefaultFontPath);
    AssetMetadata meta;
    std::error_code ec;
    if (source.empty() || !std::filesystem::exists(source, ec) ||
        !m_AssetManager.GetRegistry().TryGetAssetMetadata(source, meta))
    {
        Logger::Log::Error("AssetCollector: default UI font '{}' is not supplied by any asset source",
                           GameUIHost::kDefaultFontPath);
        return false;
    }
    if (IsCollected(meta.Guid, manifest) || TryAddAsset(meta.Guid, manifest))
        return true;

    Logger::Log::Error("AssetCollector: default UI font '{}' resolves to '{}', which is not shippable content; "
                       "move it out of there",
                       GameUIHost::kDefaultFontPath, PathToUtf8(source));
    return false;
}

std::vector<std::string> AssetCollector::CollectUIControlAssets(AssetManifest& manifest)
{
    const std::string_view source = m_AssetManager.IsSourceMounted(kAssetSourceAliasEditor) ? kAssetSourceAliasEditor
                                                                                             : kAssetSourceAliasProject;
    std::vector<std::string> missing;
    for (std::string_view path : UI::kControlAssetPaths)
    {
        const GUID guid = m_AssetManager.ResolveAssetGuid(std::string(path), source);
        if (!guid.IsNull())
            WalkDependencies(guid, manifest);
        if (guid.IsNull() || !IsCollected(guid, manifest))
            missing.emplace_back(path);
    }
    return missing;
}

namespace
{
// The end of each error for a render pipeline that cannot ship. The export cannot tell how the game will be started, so
// a game that never opens a window needs a pipeline too.
constexpr char kChooseAnotherPipeline[] = "or choose another render pipeline in Settings > Build, then export again. A "
                                          "game that runs only with --headless needs one too.";
} // namespace

bool AssetCollector::CollectRenderPipeline(const std::string& renderPipelinePath, AssetManifest& manifest)
{
    if (renderPipelinePath.empty())
        return true;

    // game.config names the pipeline by asset path. Look it up where the mounts
    // resolve it, not against the project root: the default pipelines live in the
    // editor mount.
    const std::filesystem::path source = m_AssetManager.ResolveAssetPath(PathFromUtf8(renderPipelinePath));
    std::error_code ec;
    if (source.empty() || !std::filesystem::exists(source, ec))
    {
        m_ShipErrors.push_back("The render pipeline " + renderPipelinePath +
                               " is not in the project or in an enabled package, so the exported game does not start "
                               "with a window. Restore the file, " + kChooseAnotherPipeline);
        return false;
    }
    const AssetRegistry& registry = m_AssetManager.GetRegistry();
    AssetMetadata meta;
    const bool registered = registry.TryGetAssetMetadata(source, meta);
    if (!registered)
        meta.Path = source;
    // Before the registry's answer: the scan leaves out some of the files that never ship.
    std::string alias;
    if (const std::string reason = DescribeUnshippableContent(MountRelativePath(meta, alias)); !reason.empty())
    {
        m_ShipErrors.push_back("The render pipeline " + renderPipelinePath + " never ships, because it is " + reason +
                               ", so the exported game does not start with a window. Move or rename the file, " +
                               kChooseAnotherPipeline);
        return false;
    }
    if (!registered && registry.IsStartupScanRunning(alias))
    {
        m_ShipErrors.push_back("The asset registry does not hold the render pipeline " + renderPipelinePath +
                               " yet. Wait for the asset scan to end, then export again.");
        return false;
    }
    if (!registered)
    {
        m_ShipErrors.push_back("The render pipeline " + renderPipelinePath +
                               " is not in the asset registry, so it cannot ship and the exported game does not "
                               "start with a window. The asset scan leaves out what .assetignore names and the "
                               "folders build, out, Library and Generated at the top of the assets. Move or rename "
                               "the file, " +
                               kChooseAnotherPipeline);
        return false;
    }

    Logger::Log::Info("AssetCollector: Walking dependencies for pipeline '{}'", renderPipelinePath);
    WalkDependencies(meta.Guid, manifest);
    if (IsCollected(meta.Guid, manifest))
        return true;

    // The path had no file at the start, so its GUID leads to the file that left it. A start with the file repairs that.
    m_ShipErrors.push_back("The asset registry finds another file in place of the render pipeline " + renderPipelinePath +
                           ", so it cannot ship and the exported game does not start with a window. Restart the "
                           "editor, then export again.");
    return false;
}

namespace
{

// The pass types that the Player knows before project or package code loads: the engine's own, and the types of the
// engine modules that EngineCore::EnableRenderingLoop registers.
Engine::Renderer::Pipeline::RenderPipelineNodeRegistry EngineNodeTypeRegistry()
{
    Engine::Renderer::Pipeline::RenderPipelineNodeRegistry registry;
    Engine::Renderer::Pipeline::Nodes::RegisterEngineNodeTypes(registry);
    TerrainECS::RegisterTerrainPipelineNodes(registry);
    CBTTerrainECS::RegisterCBTPipelineNodes(registry);
    TerrainGrass::RegisterTerrainGrassPipelineNodes(registry);
    Ocean::RegisterOceanPipelineNodes(registry);
    return registry;
}

// A compile issue as a clause: without the compiler's or the loader's class-name prefix and the end period, and
// naming its pass.
std::string PipelineIssueClause(const Engine::Renderer::Pipeline::PipelineIssue& issue)
{
    std::string clause = issue.message;
    for (const std::string_view prefix : {"RenderPipelineCompiler: ", "RenderPipelineAsset: "})
        if (clause.starts_with(prefix))
            clause.erase(0, prefix.size());
    while (!clause.empty() && (clause.back() == '.' || clause.back() == ' '))
        clause.pop_back();
    if (!issue.nodeId.empty() && clause.find("'" + issue.nodeId + "'") == std::string::npos)
        clause += " (pass '" + issue.nodeId + "')";
    return clause;
}

// The types of the passes that wait for the project's or a package's code (PendingScriptPass issues), each once.
std::string WaitingPassTypes(const Engine::Renderer::Pipeline::RenderPipelineBlueprint& blueprint,
                             const RenderPipelineDocument& document)
{
    std::string types;
    for (const Engine::Renderer::Pipeline::PipelineIssue& issue : blueprint.issues)
        for (const RenderPipelinePassSummary& pass : document.passes)
            if (issue.code == Engine::Renderer::Pipeline::PipelineIssueCode::PendingScriptPass &&
                pass.id == issue.nodeId && types.find("'" + pass.type + "'") == std::string::npos)
                types += (types.empty() ? "'" : ", '") + pass.type + "'";
    return types;
}

} // namespace

std::string AssetCollector::RenderPipelineShipError(const std::filesystem::path& source, std::string_view pipelinePath,
                                                    Rendering::ShaderSourceKind shaderSource,
                                                    std::vector<std::string>* outWarnings)
{
    using namespace Engine::Renderer::Pipeline;
    const std::string text = ParserExtraction::ReadFileBody(source);
    RenderPipelineAsset asset(GUID::Null(), source);
    // A text that does not parse leaves its errors on the asset, and Compile reports them.
    (void)asset.LoadFromData(std::span<const uint8>(reinterpret_cast<const uint8*>(text.data()), text.size()));
    // The project's and the packages' code is not loaded here, so a pass of a type only it registers waits
    // (an Info issue) with the passes that read its output, as in the Editor while the scripts build.
    const RenderPipelineBlueprint blueprint =
        RenderPipelineCompiler{}.Compile(asset, EngineNodeTypeRegistry(), shaderSource, UnknownPassTypes::PendingScripts);

    // A waiting pass's type may write a name that nothing here provides, so a name error does not stop the export.
    const std::string waitingTypes = WaitingPassTypes(blueprint, asset.GetDocument());
    bool nameUnchecked = false;
    // The compile carries each loader error and finds the same fault again in its own words, so the loader's line is
    // left out. An equal clause is said once.
    const std::vector<std::string>& loaderErrors = asset.GetErrors();
    std::vector<std::string> clauses;
    std::string errors;
    for (const PipelineIssue& issue : blueprint.issues)
    {
        if (issue.severity == PipelineIssueSeverity::Warning)
            Logger::Log::Warning("AssetCollector: render pipeline '{}': {}.", pipelinePath, PipelineIssueClause(issue));
        if (issue.severity != PipelineIssueSeverity::Error)
            continue;
        if (!waitingTypes.empty() && (issue.code == PipelineIssueCode::UnresolvedResource ||
                                      issue.code == PipelineIssueCode::UnwrittenResource))
        {
            nameUnchecked = true;
            continue;
        }
        if (std::find(loaderErrors.begin(), loaderErrors.end(), issue.message) != loaderErrors.end())
            continue;
        std::string clause = PipelineIssueClause(issue);
        if (std::find(clauses.begin(), clauses.end(), clause) != clauses.end())
            continue;
        errors += (errors.empty() ? "" : "; ") + clause;
        clauses.push_back(std::move(clause));
    }
    // The Player refuses each loader error, so one that the compile does not find again stops the export too.
    if (errors.empty() && !loaderErrors.empty())
    {
        PipelineIssue loaderIssue{};
        loaderIssue.message = loaderErrors.front();
        errors = PipelineIssueClause(loaderIssue);
    }
    if (nameUnchecked && outWarnings != nullptr)
        outWarnings->push_back("The render pipeline " + std::string(pipelinePath) + " has passes of types that the "
                               "project's or a package's code adds (" + waitingTypes + "). The export could not check "
                               "the resources those passes write or the passes that read them; the game checks them "
                               "when it starts.");
    if (errors.empty())
        return {};
    return "The render pipeline " + std::string(pipelinePath) + " does not compile, so the exported game does not "
           "start: " + errors + ". Correct the pipeline as each error says (the Render Pipeline editor lists them), "
           "then export again.";
}

std::unordered_set<std::string> AssetCollector::CollectComponentNames(const AssetManifest& manifest)
{
    std::unordered_set<std::string> names;
    for (const auto& entry : manifest.entries)
    {
        if (entry.type == AssetType::Scene || entry.type == AssetType::Prefab)
            SceneAssetParser::CollectComponentNames(ParserExtraction::ReadFileBody(entry.sourcePath), names);
    }
    return names;
}

namespace
{

// True when the canonical asset path `path` is `root` or lies under it; both are
// folded store keys, so case and separators do not decide.
bool IsAtOrUnder(const std::string& path, const std::string& root)
{
    return path == root || (path.size() > root.size() && path.starts_with(root) &&
                            path[root.size()] == '/');
}

} // namespace

std::vector<std::string> AssetCollector::CollectPackageRuntimeAssets(
    const ResolvedPackage& package, const std::unordered_set<std::string>& usedComponents, AssetManifest& manifest)
{
    struct ShippedRoot
    {
        std::string Key;
        std::string Label; // "<component>: <path>" for the unmatched report; empty for Shaders/
        bool Matched = false;
    };
    std::vector<ShippedRoot> roots{{AssetPaths::FoldStorePathKey("Shaders"), {}, true}};
    for (const auto& [component, paths] : package.Manifest.RuntimeAssets)
    {
        if (usedComponents.count(component) == 0)
            continue;
        for (const std::string& path : paths)
            roots.push_back({AssetPaths::FoldStorePathKey(AssetPaths::CanonicalizeStorePath(path)),
                             component + ": " + path, false});
    }

    auto& registry = m_AssetManager.GetRegistry();
    const std::filesystem::path sourceRoot = registry.GetSourceRoot(package.Alias);
    const size_t before = manifest.entries.size();
    for (const GUID& guid : registry.GetAssetsForSource(package.Alias))
    {
        AssetMetadata meta;
        std::string relative;
        if (!registry.TryGetAssetMetadata(guid, meta) ||
            !AssetPaths::TryMakeCanonicalRelativePath(sourceRoot, meta.Path, relative))
            continue;
        const std::string key = AssetPaths::FoldStorePathKey(relative);
        bool ships = false;
        for (ShippedRoot& root : roots)
        {
            if (IsAtOrUnder(key, root.Key))
                ships = root.Matched = true;
        }
        if (ships)
            WalkDependencies(guid, manifest);
    }

    std::vector<std::string> unmatched;
    for (const ShippedRoot& root : roots)
    {
        if (!root.Matched)
            unmatched.push_back(root.Label);
    }
    Logger::Log::Info("AssetCollector: package '{}' adds {} asset(s) from its Shaders/ folder and runtimeAssets",
                      package.Alias, manifest.entries.size() - before);
    return unmatched;
}

} // namespace GameEngine
