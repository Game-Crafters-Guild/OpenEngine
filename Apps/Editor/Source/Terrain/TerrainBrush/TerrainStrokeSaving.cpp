#include "Terrain/TerrainBrush/TerrainStrokeSaving.h"

#include "Editor/Entities/EntityDisplayName.h"
#include "Scene/SubsceneChanges/SubsceneChangeNotice.h"
#include "SceneView/SceneViewNoticeOverlay.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/SceneSubsceneInstance.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Scene/SceneIO.h"
#include "Types/PathUtils.h"

#include <filesystem>
#include <format>
#include <string>
#include <system_error>
#include <utility>

namespace GameEngine::Editor::SceneTools
{

bool SaveKeepsStroke(ECS::World& world, ECS::EntityHandle entity, const GUID& data)
{
    if (!Scene::IsEntityOfSubscene(world, entity))
        return true;
    const AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    return assets && !data.IsNull() && assets->GetRegistry().HasAssetMetadata(data);
}

void ShowStrokeNotKeptNotice(ECS::World& world, ECS::EntityHandle terrain)
{
    const bool isRoot = world.HasComponent<Components::SceneSubsceneInstance>(terrain);
    ShowSubsceneChangeNotice(world, isRoot ? terrain : Scene::FindSubsceneOf(world, terrain));
}

std::filesystem::path FindFileOnDisk(const GUID& data)
{
    const AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    AssetMetadata metadata{};
    if (!assets || data.IsNull() || !assets->GetRegistry().TryGetAssetMetadata(data, metadata))
        return {};
    std::filesystem::path extended;
    std::error_code error;
    const bool isThere = std::filesystem::exists(FileSystem::SystemPathOf(metadata.Path, extended), error) || error;
    return isThere ? metadata.Path.OnDisk() : std::filesystem::path{};
}

void ShowUnreadFileNotice(const ECS::World& world, ECS::EntityHandle zone, const std::filesystem::path& file)
{
    const std::filesystem::path relative = RelativePathUnderRoot(file, EngineCore::GetInstance().GetWorkspaceRoot());
    std::string text = std::format("The brush does not paint \"{}\", because its data file does not read: {}. Close the "
                                   "program that uses the file, or get the file from version control again. Then paint "
                                   "again.",
                                   EntityDisplayName(world, zone), PathToUtf8(relative.empty() ? file : relative));
    Logger::Log::Warning("Terrain Brush: {}", text);
    ShowSceneViewNotice(std::move(text));
}

} // namespace GameEngine::Editor::SceneTools
