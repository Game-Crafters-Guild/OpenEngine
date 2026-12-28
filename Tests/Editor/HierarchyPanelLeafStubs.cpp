// Leaf definitions for HierarchyPanelSelectionTests: these handle asset drops, entity creation
// presets, model thumbnails, Polyhaven downloads, the Assets panel, and Play Mode queries. The tests call
// only PrefabService::Place, which places an empty root so a prefab drop has a root to select.

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetCreation.h"
#include "Assets/Polyhaven/PolyhavenDownloadManager.h"
#include "Assets/Polyhaven/PolyhavenPlaceholderFactory.h"
#include "Assets/Polyhaven/PolyhavenService.h"
#include "Components/Rendering/Light.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Editor/Assets/AsyncAssetHelpers.h"
#include "Editor/Entities/EntityMaterialTextureAssign.h"
#include "Editor/Entities/SkyboxEntityFactory.h"
#include "Editor/Entities/SpriteEntityFactory.h"
#include "Inspectors/ComponentPresets.h"
#include "Panels/AssetsPanel.h"
#include "PlayMode/PlayModeManager.h"
#include "Prefabs/PrefabService.h"
#include "SceneView/SceneViewDropPlacement.h"
#include "Sky/SkyEnvironment/SkyEnvironmentCreation.h"
#include "Terrain/TerrainEntityProvisioning.h"
#include "Thumbnails/ModelThumbnail/ModelThumbnailHandler.h"
#include "Types/PathUtils.h"

namespace GameEngine
{
std::filesystem::path PolyhavenService::GetThumbnailPath(const std::string&) { return {}; }
std::filesystem::path PolyhavenService::FindDownloadedFile(const std::string&, const std::filesystem::path&) { return {}; }
std::filesystem::path PolyhavenService::FindCachedDownloadFile(const std::string&) { return {}; }
std::filesystem::path PolyhavenService::MoveDownloadToProject(const std::filesystem::path&,
                                                              const std::filesystem::path&,
                                                              const std::filesystem::path&)
{
    return {};
}

uint32_t PolyhavenDownloadManager::StartDownloadForPlaceholder(const std::string&, const std::string&,
                                                               const std::filesystem::path&, ECS::EntityHandle,
                                                               ECS::World*)
{
    return 0;
}
bool PolyhavenDownloadManager::IsDownloadingOrCompleted(const std::string&) const { return false; }
uint32_t PolyhavenDownloadManager::StartEarlyDownload(const std::string&, const std::string&,
                                                      const std::filesystem::path&)
{
    return 0;
}
void PolyhavenDownloadManager::AssignPlaceholder(const std::string&, ECS::EntityHandle, ECS::World*) {}

PolyhavenPlaceholderFactory::PlaceholderResult PolyhavenPlaceholderFactory::Create(
    ECS::World&, Engine::Renderer::RenderServices&, AssetManager*, const std::string&, const std::string&,
    const Mathematics::WorldPosition&, const Mathematics::WorldPosition&, const std::filesystem::path&,
    ECS::EntityHandle, bool)
{
    return {};
}

void AssetsPanel::NavigateToAndSelectAsset(const std::filesystem::path&) {}

std::string ModelThumbnailHandler::GetOrRequestByGuid(const GUID&, bool) { return {}; }
} // namespace GameEngine

namespace GameEngine::Editor
{
PrefabService::PrefabService(AssetManager& assets) : m_Assets(assets) {}
ECS::EntityHandle PrefabService::Place(ECS::World& world, const std::filesystem::path&, const Components::Transform& at,
                                       ECS::EntityHandle)
{
    (void)m_Assets;
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, at);
    return root;
}

bool PlayModeManager::IsRuntimeEntity(ECS::EntityHandle) const { return false; }

void RunWhenAssetLoaded(AssetManager&, const GUID&, AssetLoadPriority, UIElement*, const ECS::World*,
                        std::function<void()>, std::string)
{
}

bool IsHdriPath(const std::filesystem::path&) { return false; }
ECS::EntityHandle CreateSkyboxEntityFromHdri(ECS::World&, AssetManager&, const std::filesystem::path&,
                                             std::string_view, std::string_view)
{
    return {};
}
ECS::EntityHandle CreateSkyboxEntityFromPolyhavenHdri(ECS::World&, const EditorContext&, std::string_view,
                                                      std::string_view, EditorChangeNotifications*)
{
    return {};
}
ECS::EntityHandle CreateSpriteEntityFromTexture(ECS::World&, Engine::Renderer::RenderServices&, AssetManager&,
                                                const std::filesystem::path&, const Mathematics::Vector3&, bool)
{
    return {};
}
ECS::EntityHandle CreateSkyEnvironmentEntity(ECS::World&, UndoRedoService*, EditorChangeNotifications*) { return {}; }
ECS::EntityHandle CreateTerrainEntity(ECS::World&, UndoRedoService*, EditorChangeNotifications*,
                                      CBTTerrainECS::TerrainPreset)
{
    return {};
}
Components::Light MakeDefaultDirectionalLight() { return {}; }

bool IsPlacedModelFile(const std::filesystem::path& file)
{
    return GetAssetTypeFromExtension(PathToUtf8(file.extension())) == AssetType::Model;
}
std::string DescribeUnplaceableFile(const std::filesystem::path&) { return {}; }
std::string DescribeRefusedDrop(std::span<const std::filesystem::path>) { return {}; }

void ExportModelMaterials(const std::filesystem::path&, const GUID&, const std::vector<ECS::EntityHandle>&,
                          ECS::World&, AssetManager&)
{
}

bool AssignTextureToEntityMaterialSlot(ECS::World&, ECS::EntityHandle, const GUID&, std::string_view,
                                       TextureOnMeshAssignState*, const char*)
{
    return false;
}
void SetEntityMaterialPointer(ECS::World&, ECS::EntityHandle, const GUID&) {}
bool RestoreMaterialTextureSlot(const TextureOnMeshAssignState&) { return false; }
bool ReplayMaterialTextureSlot(TextureOnMeshAssignState&) { return false; }
} // namespace GameEngine::Editor
