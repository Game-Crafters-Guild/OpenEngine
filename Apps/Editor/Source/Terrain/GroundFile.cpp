#include "Terrain/GroundFile.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetPathKey.h"
#include "Assets/AssetRegistry.h"
#include "Components/Terrain/Terrain.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "TerrainECS/TerrainService.h"

#include <algorithm>
#include <format>

namespace GameEngine::Editor
{

std::filesystem::path GroundFileOf(const GUID& ground)
{
    const AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    AssetMetadata file{};
    if (!assets || ground.IsNull() || !assets->GetRegistry().TryGetAssetMetadata(ground, file))
        return {};
    return file.Path;
}

bool NamesGround(const GUID& reference, const GUID& ground, const std::filesystem::path& file)
{
    return reference == ground || (!file.empty() && AssetPathKey(GroundFileOf(reference)) == AssetPathKey(file));
}

bool IsFileOfPackage(const std::filesystem::path& file)
{
    const AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets || file.empty())
        return false;
    const std::filesystem::path source = assets->GetRegistry().GetSourceRootOf(file);
    return !source.empty() && AssetPathKey(source) != AssetPathKey(assets->GetRegistry().GetAssetRoot());
}

bool IsGroundOfPrefab(const GUID& ground, const std::filesystem::path& file)
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets)
        return false;
    AssetRegistry& registry = assets->GetRegistry();
    const auto namesGround = [&](const GUID& prefab)
    {
        return std::ranges::any_of(registry.GetDependencies(prefab),
                                   [&](const GUID& reference) { return NamesGround(reference, ground, file); });
    };
    return std::ranges::any_of(registry.GetProjectAssetsByType(AssetType::Prefab), namesGround);
}

std::string UnsavedSculptRefusal(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* terrain = world.GetComponent<Components::Terrain>(entity);
    const TerrainECS::TerrainService* service = TerrainECS::TerrainService::TryGet();
    if (!terrain || !service || !service->PlanetHeightLayerNeedsSave(entity, terrain->HeightLayerGuid.ToGuid()))
        return {};
    return std::format("\"{}\" has sculpt strokes that are not saved, and another height layer would drop them. Save "
                       "the scene, then try again.",
                       EntityDisplayName(world, entity));
}

} // namespace GameEngine::Editor
