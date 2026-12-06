#pragma once

// Places prefab instances into a world: each prefab resolved once into a template of the prefab
// library and each instance a batch clone of it, or, for the override writer's templates, each
// instance placed from its file's text; then the instance's override lines applied. Private to the
// scene IO sources.

#include "ECS/EntityRemap.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/SceneDoc.h"
#include "Types/FlatMap.h"
#include "Types/StringHash.h"
#include "Types/Types.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Components
{
struct Transform;
}

namespace GameEngine::Scene
{

// What a template build records beyond the entities it places: every entity it created, in
// creation order, with the file (an index into `files`) and header line that author it, and every
// prefab file it read.
struct TemplateBuildLog
{
    std::vector<ECS::EntityHandle> entities;
    std::vector<PrefabTemplate::Origin> origins;
    std::vector<std::filesystem::path> files;
};

// A prefab file read once for one load or save, with the tables its lines resolve against.
struct ParsedPrefab
{
    std::filesystem::path path;
    std::shared_ptr<const SceneDoc> doc;
    SceneReadContext ctx;
};

// What one load (or one save's template placement) shares across the prefab instances it places.
struct PrefabPlacement
{
    ECS::World& world;
    const SceneLoadOptions& options;
    SceneDegradation* degradation = nullptr;

    // The document a load instantiates: each prefab comes from its sources, and the placement reads no
    // file. Null for a placement outside a load, which reads each prefab file.
    const SceneDocumentFiles* files = nullptr;

    // Each prefab file parsed once, by its absolute path. A scene places thousands of instances
    // of a few hundred prefabs.
    FlatMap<std::string, std::unique_ptr<ParsedPrefab>> parsedByPath;

    // The prefab files being placed, outermost first: a file already on the chain closes a cycle.
    std::vector<std::filesystem::path> chain;

    // Every hashed scene identity the load assigned, with its path; two paths with one identity
    // are refused. A path that fits the tag is its own identity and cannot collide.
    FlatMap<std::string, std::string> pathByHashedTag;

    // True: each instance is a clone of a template in `library` (one this placement creates and
    // owns when none is set before the first instance). False: each instance is placed from its
    // file's text, as a template build does.
    bool usesLibrary = false;
    PrefabLibrary* library = nullptr;
    std::unique_ptr<PrefabLibrary> ownedLibrary;

    // Builds templates into the library's world; created with the first template.
    std::unique_ptr<PrefabPlacement> templateBuild;

    // False while a template is built: the library holds no scene identities (SceneEntityTag).
    bool writesSceneTags = true;

    // Set while a template is built.
    TemplateBuildLog* buildLog = nullptr;

    // Reused by every clone.
    ECS::EntityRemap remap;

    PrefabPlacement(ECS::World& targetWorld, const SceneLoadOptions& loadOptions, SceneDegradation* loadDegradation);
    ~PrefabPlacement();
};

// The entities of one placed prefab instance with their addresses under its root, in template
// order. The root is at the empty address.
struct PlacedPrefab
{
    ECS::EntityHandle root{};
    std::vector<std::pair<std::string, ECS::EntityHandle>> members;
};

// Resolves the template of `section` into `placement`'s library (reusing a resident one) and writes
// its entity count to `outCount`. False, with the failure recorded, when the template cannot be built.
bool ResolveInstanceEntityCount(PrefabPlacement& placement, const SceneReadContext& ownerContext,
                                const std::filesystem::path& ownerFile, const SceneDoc& ownerDoc,
                                const SceneDoc::PrefabInstanceSection& section, std::size_t& outCount,
                                const LoadFailure& failure);

// Places the prefab `section` names at `instancePath`; the section's override lines are the caller's.
bool PlaceInstanceSection(PrefabPlacement& placement, const SceneReadContext& ownerCtx,
                          const std::filesystem::path& ownerFile, const SceneDoc& ownerDoc,
                          const SceneDoc::PrefabInstanceSection& section, const std::string& instancePath,
                          PlacedPrefab& out, const LoadFailure& failure);

// `file` as it is spelled on disk, relative to `assetRoot` when the file is inside it. The registry
// gives paths in lower case; the file on disk has the name that the user wrote.
std::string PathAsSpelledOnDisk(const std::filesystem::path& file, const std::filesystem::path& assetRoot);

// Builds the template of the prefab file at `path` (absolute, lexically normal) into `library`, a
// new generation when it is resident; `source` is its asset GUID, or null. Null, with `error`
// naming the file, the line and the fix, when the prefab cannot be placed.
const PrefabTemplate* BuildTemplateFromFile(PrefabLibrary& library, const std::filesystem::path& path,
                                            const GUID& source, const SceneLoadOptions& options, std::string& error);

// A prefab file whose template is built: its path (absolute, lexically normal) and its asset GUID, or null.
struct PrefabFileToBuild
{
    std::filesystem::path Path;
    GUID Source;
};

// Builds the template of each of `files` into `library`, as BuildTemplateFromFile does, through one
// placement: a prefab nested in several of them is read once. Returns one error for each file, in order:
// empty when its template was built.
std::vector<std::string> BuildTemplatesFromFiles(PrefabLibrary& library, std::span<const PrefabFileToBuild> files,
                                                 const SceneLoadOptions& options);

// Holds in `library`, for `world`, every prefab a PrefabRef field of `entities` (in `world`) names,
// building the ones that are not resident through `options.Read.AssetResolver` (and, through their own
// PrefabRef fields, the prefabs they name). A prefab that cannot be read is logged and skipped.
void HoldReferencedPrefabs(PrefabLibrary& library, ECS::World& world, const SceneLoadOptions& options,
                           std::span<const ECS::EntityHandle> entities);

// Clones `prefab` into `world` with its root at `at` under `parent`, marked with `source`; the
// clones are remap.GetTargets(), in template order. Null when the clone fails.
ECS::EntityHandle SpawnTemplate(ECS::World& world, const PrefabLibrary& library, const PrefabTemplate& prefab,
                                const GUID& source, const Components::Transform& at, ECS::EntityHandle parent,
                                ECS::EntityRemap& remap);

// The scene identities `world` uses, so a new instance gets an id no entity has.
FastHashSet<std::string, StringHash, std::equal_to<>> CollectSceneIdentities(ECS::World& world);

// Places every [prefab] section of `doc` and applies its override lines.
bool PlaceSceneInstances(PrefabPlacement& placement, SceneReadContext& sceneCtx,
                         const std::filesystem::path& sceneFilePath, const SceneDoc& doc, const std::string& idPrefix,
                         Instantiated& out, const LoadFailure& failure);

} // namespace GameEngine::Scene
