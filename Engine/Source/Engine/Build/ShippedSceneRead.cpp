#include "Engine/Build/ShippedSceneRead.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/ShipRules.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "Types/FlatSet.h"
#include "Types/PathUtils.h"

namespace GameEngine
{
namespace
{
// `file` as it is spelled on disk: relative to the project's asset root, as the scene list shows it, or the whole path
// for a file of another mount.
std::string NameInProject(const std::filesystem::path& file, const std::filesystem::path& projectAssetRoot)
{
    std::string name = ShipRules::SpelledRelativePath(projectAssetRoot, file);
    return name.empty() ? PathToUtf8(file) : name;
}

// Why the export has no `file` and what to do, or empty when the manifest holds it. The asset scan and the collection
// leave a file out without an error.
std::string DescribeLeftOut(const AssetManager& assets, const AssetManifest& manifest,
                            const std::filesystem::path& file)
{
    const AssetRegistry& registry = assets.GetRegistry();
    AssetMetadata meta;
    const bool registered = registry.TryGetAssetMetadata(file, meta);
    if (registered && manifest.ContainsGuid(registry.ResolveGuid(meta.Guid)))
        return {};
    if (!registered && registry.IsStartupScanRunning(assets.GetSourceAliasForPath(file)))
        return "which the asset registry does not hold yet. Wait for the asset scan to end, then export again.";
    return "which never ships. An export leaves out hidden files, files in an Editor, obj or bin folder, what "
           ".assetignore names, and the folders build, out, Library and Generated at the top of the assets. Move or "
           "rename that file, or remove it from the scene, then export again.";
}

// The place and the reason of a fault that a read found.
std::string DescribeFault(const Scene::SceneIOError& fault, const std::filesystem::path& projectAssetRoot)
{
    const std::string line = fault.line > 0 ? ":" + std::to_string(fault.line) : std::string();
    return NameInProject(fault.file, projectAssetRoot) + line + ": " + fault.message;
}

// Finds what the exported game does not have of one scene that reads.
class ShippedSceneCheck
{
  public:
    ShippedSceneCheck(const AssetManager& assets, const AssetManifest& manifest,
                      const std::filesystem::path& projectAssetRoot, const Scene::SceneDocumentFiles& read)
        : m_Assets(assets), m_Manifest(manifest), m_ProjectAssetRoot(projectAssetRoot), m_Read(read)
    {
    }

    // Adds a line for each file that the scene `doc` or a subscene in it places and that the game does not have, and
    // for each reason. `scene` is the path of the scene as the texts show it.
    void DescribeLostFiles(const Scene::SceneDoc& doc, const std::string& scene, std::vector<std::string>& outErrors,
                           std::vector<std::string>& outWarnings)
    {
        DescribeLostPrefabs(doc, "The scene " + scene, true, outErrors);
        DescribeLostSubscenes(doc, scene, {}, true, outErrors, outWarnings);
    }

  private:
    // `owner` is the subject of the lines for `doc`, which has the instances.
    void DescribeLostPrefabs(const Scene::SceneDoc& doc, const std::string& owner, bool isOn,
                             std::vector<std::string>& outLines) const
    {
        const std::string hasNoParts = owner + " has prefab instances without parts in the exported game";
        FlatSet<std::string> faults;
        for (const Scene::SceneDoc::PrefabInstanceSection& section : doc.prefabInstances)
        {
            if (!section.readError)
                continue;
            if (std::string fault = DescribeFault(*section.readError, m_ProjectAssetRoot); faults.Insert(fault))
                outLines.push_back(hasNoParts + ". " +
                                   (isOn ? "Repair the prefab, or remove the instance, then export again. " : "") +
                                   fault);
        }
        FlatSet<std::string> files;
        AddPrefabs(doc, files);
        for (const std::string& prefab : files)
        {
            if (const std::string leftOut = DescribeSourceLeftOut(prefab); !leftOut.empty())
                outLines.push_back(hasNoParts + leftOut);
        }
    }

    // A subscene that is switched off, or is inside such a one, warns. A file that is placed more than once gives its
    // lines for the first subscene that is on and for the first that is off.
    void DescribeLostSubscenes(const Scene::SceneDoc& doc, const std::string& scene, const std::string& idPrefix,
                               bool isOn, std::vector<std::string>& outErrors, std::vector<std::string>& outWarnings)
    {
        for (const Scene::SceneDoc::Subscene& subscene : doc.subscenes)
        {
            const std::string id = idPrefix + subscene.id;
            const bool isSubsceneOn = isOn && subscene.enabled;
            const std::string owner = "The subscene " + id + " of the scene " + scene +
                                      (isSubsceneOn ? "" : " is switched off, and it");
            const std::string hasNoObjects = owner + " has no objects in the exported game";
            std::vector<std::string>& lines = isSubsceneOn ? outErrors : outWarnings;
            if (subscene.readError)
            {
                lines.push_back(hasNoObjects + ". " +
                                (isSubsceneOn ? "Repair the file, or switch the subscene off, then export again. "
                                              : "") +
                                DescribeFault(*subscene.readError, m_ProjectAssetRoot));
                continue;
            }
            const std::string file = SourcePath(doc, subscene.sourceResourceId);
            const auto* source = m_Read.Sources.Find(file);
            if (!source || !(isSubsceneOn ? m_FilesOn : m_FilesOff).Insert(file))
                continue;
            if (const std::string leftOut = DescribeSourceLeftOut(file); !leftOut.empty())
                lines.push_back(hasNoObjects + leftOut);
            DescribeLostPrefabs(**source, owner, isSubsceneOn, lines);
            DescribeLostSubscenes(**source, scene, id + ".", isSubsceneOn, outErrors, outWarnings);
        }
    }

    static std::string SourcePath(const Scene::SceneDoc& doc, const std::string& resource)
    {
        const std::filesystem::path* file = doc.resolvedResourcePaths.Find(resource);
        return file ? PathToUtf8(file->lexically_normal()) : std::string();
    }

    // Adds the path of each prefab that `doc` places, and of each prefab in those.
    void AddPrefabs(const Scene::SceneDoc& doc, FlatSet<std::string>& files) const
    {
        for (const Scene::SceneDoc::PrefabInstanceSection& section : doc.prefabInstances)
        {
            const std::string file = SourcePath(doc, section.sourceResourceId);
            if (const auto* source = m_Read.Sources.Find(file); source && files.Insert(file))
                AddPrefabs(**source, files);
        }
    }

    // The clause for the file at `source`, or empty when the export has it.
    std::string DescribeSourceLeftOut(const std::string& source) const
    {
        const std::filesystem::path file = PathFromUtf8(source);
        const std::string leftOut = DescribeLeftOut(m_Assets, m_Manifest, file);
        return leftOut.empty() ? leftOut
                               : ", because it places " + NameInProject(file, m_ProjectAssetRoot) + ", " + leftOut;
    }

    const AssetManager& m_Assets;
    const AssetManifest& m_Manifest;
    const std::filesystem::path& m_ProjectAssetRoot;
    const Scene::SceneDocumentFiles& m_Read;
    FlatSet<std::string> m_FilesOn;
    FlatSet<std::string> m_FilesOff;
};
} // namespace

std::vector<std::string> DescribeScenesThatDoNotLoad(AssetManager& assets, const AssetManifest& manifest,
                                                     const std::filesystem::path& projectAssetRoot,
                                                     std::vector<std::string>& outWarnings)
{
    Scene::AssetManagerSceneResolver resolver(assets, projectAssetRoot,
                                              Scene::AssetManagerSceneResolver::UnknownFile::AssignGuid);
    const Scene::SceneReadOptions options{.AssetResolver = &resolver,
                                          .AssetRootOverride = projectAssetRoot,
                                          .ProjectRoot = projectAssetRoot.parent_path()};
    std::vector<std::string> errors;
    for (const AssetManifestEntry& entry : manifest.entries)
    {
        // A scene file of another program has the same asset type, and the game never opens it.
        if (entry.type != AssetType::Scene || LowerCaseExtension(entry.sourcePath) != ".scene")
            continue;
        const std::string scene = NameInProject(entry.sourcePath, projectAssetRoot);
        const Scene::SceneReadResult read = Scene::ReadSceneDocument(entry.sourcePath, options);
        if (!read)
        {
            errors.push_back("The exported game cannot load the scene " + scene +
                             ". Repair the file, remove the scene from the build's scene list, or change its ship "
                             "rule, then export again. " +
                             DescribeFault(*read.Error, projectAssetRoot));
            continue;
        }
        const Scene::SceneDocumentFiles& files = *read.Document.Files;
        ShippedSceneCheck(assets, manifest, projectAssetRoot, files)
            .DescribeLostFiles(files.Scene, scene, errors, outWarnings);
    }
    return errors;
}
} // namespace GameEngine
