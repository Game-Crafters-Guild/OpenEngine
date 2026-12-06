#pragma once

// The scene files of a build and its prefabs that ship by an Always rule, read on a job with no world
// (designs/rendering/far-representation.md, 3h): the editor counts the impostor combinations that they place.

#include "AssetCore/GUID.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/SceneIO.h"
#include "Types/Types.h"

#include <atomic>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

namespace GameEngine
{
class AssetManager;

namespace Editor
{

/// A read of a build's scene files. The frame thread reads Documents once the job is done. A document resolves asset
/// references through Resolver when it is put into a world, so the resolver lives as long as the documents.
struct FarBuildSceneRead
{
    /// A prefab that ships by an Always rule (designs/rendering/far-representation.md, 3f), read as a document.
    struct AlwaysPrefab
    {
        GUID Prefab;
        Scene::SceneDocument Document;
    };

    AssetManager* Assets = nullptr;
    // Copied at the start: the frame thread can change the roots and the sources while the job runs. The job reads
    // the registry, which locks; an authored path with a source prefix also reads the asset manager's list of
    // sources (ResolveAssetPath) with no lock, as every caller of that function does.
    std::filesystem::path ProjectRoot;
    // True when ProjectRoot is the staging root that the Editor starts on without a project
    // (EngineCore::IsWorkspaceRootFallback).
    bool ProjectRootIsStaging = false;
    std::filesystem::path AssetRoot;
    // The asset source whose Always prefabs ReadFarAlwaysPrefabs reads, its root, and the folder that the build
    // collects under (AssetCollector::LoadShipRules); empty for a read of scenes only.
    std::string ShipSource;
    std::filesystem::path ShipSourceRoot;
    std::filesystem::path ShipRuleRoot;
    std::unique_ptr<Scene::AssetManagerSceneResolver> Resolver;
    Vector<Scene::SceneDocument> Documents;
    Vector<AlwaysPrefab> AlwaysPrefabs;
    // Set by the frame thread when the read is dropped; the job reads no further scene.
    std::atomic<bool> Cancelled = false;
};

/// Frame thread: a read of the engine's project, with the engine's roots of now, the root of the asset source
/// `shipSource` and `shipRuleRoot`, the folder whose rule files the build reads (both empty for a read of scenes only).
std::shared_ptr<FarBuildSceneRead> StartFarBuildSceneRead(AssetManager& assets, std::string shipSource,
                                                          std::filesystem::path shipRuleRoot);

/// Runs as a job: reads each scene of `scenes`, a path under the project's Assets folder, until the read is
/// cancelled. A scene that does not read is not counted and logs one warning.
void ReadFarBuildScenes(FarBuildSceneRead& read, std::span<const std::string> scenes);

/// Runs as a job, after ReadFarBuildScenes: reads each prefab of the read's ship source that the build ships by an
/// Always rule (AssetCollector::FindAlwaysShipped); none when the rules hold an error, which fails the build. A prefab
/// that does not read is not counted and logs one warning.
void ReadFarAlwaysPrefabs(FarBuildSceneRead& read);

} // namespace Editor
} // namespace GameEngine
