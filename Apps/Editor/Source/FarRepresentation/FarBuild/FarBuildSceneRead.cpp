#include "FarRepresentation/FarBuild/FarBuildSceneRead.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/ShipRules.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"

#include <vector>

namespace GameEngine::Editor
{

std::shared_ptr<FarBuildSceneRead> StartFarBuildSceneRead(AssetManager& assets, std::string shipSource,
                                                          std::filesystem::path shipRuleRoot)
{
    auto read = std::make_shared<FarBuildSceneRead>();
    read->Assets = &assets;
    read->ProjectRoot = EngineCore::GetInstance().GetWorkspaceRoot();
    read->ProjectRootIsStaging = EngineCore::GetInstance().IsWorkspaceRootFallback();
    read->AssetRoot = EngineCore::GetInstance().GetResolvedAssetRoot();
    if (!shipSource.empty())
        read->ShipSourceRoot = assets.GetRegistry().GetSourceRoot(shipSource);
    read->ShipSource = std::move(shipSource);
    read->ShipRuleRoot = std::move(shipRuleRoot);
    return read;
}

void ReadFarBuildScenes(FarBuildSceneRead& read, std::span<const std::string> scenes)
{
    read.Resolver = std::make_unique<Scene::AssetManagerSceneResolver>(
        *read.Assets, read.AssetRoot, Scene::AssetManagerSceneResolver::UnknownFile::AssignGuid);
    const Scene::SceneReadOptions options{.AssetResolver = read.Resolver.get(),
                                          .AssetRootOverride = read.Resolver->GetAssetRoot(),
                                          .ProjectRoot = read.ProjectRoot};
    const std::filesystem::path assetRoot = read.ProjectRoot / "Assets";
    for (const std::string& scenePath : scenes)
    {
        if (read.Cancelled.load(std::memory_order_relaxed))
            return;
        const std::filesystem::path path = assetRoot / scenePath;
        Scene::SceneReadResult scene = Scene::ReadSceneDocument(path, options);
        if (scene)
            read.Documents.push_back(std::move(scene.Document));
        else
            Logger::Log::Warning("Impostors: build scene '{}' does not read; its placements are not counted. Fix the "
                                 "scene file, or remove it from the build's scene list, then build again.",
                                 PathToUtf8(path));
    }
}

void ReadFarAlwaysPrefabs(FarBuildSceneRead& read)
{
    const AssetRegistry& registry = read.Assets->GetRegistry();
    const std::filesystem::path& sourceRoot = read.ShipSourceRoot;
    if (sourceRoot.empty() || !read.Resolver || read.Cancelled.load(std::memory_order_relaxed))
        return;
    // The rules and the roots of the build's content walk: a rule error fails the build, which then ships nothing.
    std::vector<std::string> ruleErrors;
    const ShipRules rules =
        AssetCollector::LoadShipRules(registry, read.ShipSource, read.ShipRuleRoot, sourceRoot, ruleErrors);
    if (!ruleErrors.empty())
        return;
    std::vector<std::string> keptOut;
    const Scene::SceneReadOptions options{.AssetResolver = read.Resolver.get(),
                                          .AssetRootOverride = read.Resolver->GetAssetRoot(),
                                          .ProjectRoot = read.ProjectRoot};
    for (const GUID& asset : AssetCollector::FindAlwaysShipped(registry, read.ShipSource, rules, sourceRoot, keptOut))
    {
        if (read.Cancelled.load(std::memory_order_relaxed))
            return;
        AssetMetadata metadata{};
        if (!registry.TryGetAssetMetadata(asset, metadata) || metadata.Type != AssetType::Prefab)
            continue;
        const std::filesystem::path& given = metadata.Path;
        const std::filesystem::path file = given.is_relative() ? sourceRoot / given : given;
        Scene::SceneReadResult prefab = Scene::ReadSceneDocument(file, options);
        if (prefab)
            read.AlwaysPrefabs.push_back({asset, std::move(prefab.Document)});
        else
            Logger::Log::Warning("Impostors: prefab '{}' ships by an Always rule but does not read; its placements are "
                                 "not counted. Fix or remove the prefab file, then build again.",
                                 PathToUtf8(file));
    }
}

} // namespace GameEngine::Editor
