#pragma once

#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneEngineEmbedMaterializer.h"

#include <filesystem>

namespace GameEngine
{
class AssetManager;
}

namespace GameEngine::Scene
{
// What a runtime scene load reads with: the asset resolver over `assets` (a file the registry does not
// know gets a GUID in memory and is not listed), the asset and project roots, and the embed
// materializer. Options points into the members, so the object does not copy.
struct EngineSceneLoadOptions
{
    EngineSceneLoadOptions(AssetManager& assets, const std::filesystem::path& assetRoot,
                           const std::filesystem::path& projectRoot)
        : Resolver(assets, assetRoot, AssetManagerSceneResolver::UnknownFile::AssignGuid)
        , Materializer(assets)
    {
        Options.Read.AssetResolver = &Resolver;
        Options.Read.AssetRootOverride = Resolver.GetAssetRoot();
        Options.Read.ProjectRoot = projectRoot;
        Options.EmbedMaterializer = &Materializer;
    }
    EngineSceneLoadOptions(const EngineSceneLoadOptions&) = delete;
    EngineSceneLoadOptions& operator=(const EngineSceneLoadOptions&) = delete;

    AssetManagerSceneResolver Resolver;
    SceneEngineEmbedMaterializer Materializer;
    SceneLoadOptions Options;
};
} // namespace GameEngine::Scene
