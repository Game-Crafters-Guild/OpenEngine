// Leaf stubs for the asset drop in SceneViewportTests: the editor code SceneViewportDrop.cpp calls, which this
// target does not compile. Each returns the empty result of its function; MakePointerRay and HideDragPill also
// record their calls (SceneViewportDropLeafStubs.h), as do ShowDragPill and HideDragPill; the controller and its
// gizmos are built empty on a world.

#include "SceneViewportDropLeafStubs.h"

#include "Assets/AssetCreation.h"
#include "Assets/DownloadPillOverlay.h"
#include "Assets/Polyhaven/PolyhavenDownloadManager.h"
#include "Assets/Polyhaven/PolyhavenPlaceholderFactory.h"
#include "Assets/Polyhaven/PolyhavenService.h"
#include "Editor/Assets/AsyncAssetHelpers.h"
#include "Editor/Entities/EntityMaterialTextureAssign.h"
#include "Editor/Entities/SkyboxEntityFactory.h"
#include "Editor/Entities/SpriteEntityFactory.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "Editor/Settings/ProjectUIScaleBinding.h"
#include "EditorContext.h"
#include "Engine/GameUI/GameUIHost.h"
#include "Mathematics/WorldRay.h"
#include "Prefabs/PrefabService.h"
#include "Scene/SceneRaycast.h"
#include "SceneView/MeasureSceneGizmo.h"
#include "SceneView/SceneViewController.h"
#include "SceneView/SceneViewDropPlacement.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "SceneView/SceneViewport/SceneViewportEdits.h"
#include "SceneView/SplineTool/SplineTool.h"

namespace GameEngine
{
std::vector<Editor::TestStubs::PointerRayCall>& Editor::TestStubs::PointerRayCalls()
{
    static std::vector<PointerRayCall> s_Calls;
    return s_Calls;
}
std::vector<const DownloadPillOverlay*>& Editor::TestStubs::HiddenPillOverlays()
{
    static std::vector<const DownloadPillOverlay*> s_Overlays;
    return s_Overlays;
}
std::vector<Editor::TestStubs::DragPillCall>& Editor::TestStubs::DragPillCalls()
{
    static std::vector<DragPillCall> s_Calls;
    return s_Calls;
}

SceneViewController::SceneViewController(Engine::Renderer::RenderServices* renderServices, ECS::World& world)
    : m_RenderServices(renderServices)
    , m_MeasureSceneGizmo(world)
    , m_SplineSceneGizmo(world)
    , m_World(&world)
{
}
SceneViewController::~SceneViewController() = default;
Editor::ProjectUIScaleBinding::ProjectUIScaleBinding() {}
Editor::SceneTools::MeasureSceneGizmo::MeasureSceneGizmo(ECS::World& world)
    : m_World(&world)
{
}
std::shared_ptr<Editor::SceneTools::SplineInteractionState> Editor::SceneTools::AcquireSplineInteractionState(ECS::World&)
{
    return {};
}
void Editor::MarkupGizmo::Render(SceneTools::GizmoRenderContext&) {}
void Editor::SceneTools::CameraFrameGizmo::Render(GizmoRenderContext&) {}
void Editor::SceneTools::ComponentGizmos::Render(GizmoRenderContext&) {}
void Editor::SceneTools::DDGIVolumeGizmo::Render(GizmoRenderContext&) {}
void Editor::SceneTools::HoverGizmo::Render(GizmoRenderContext&) {}
void Editor::SceneTools::LightGizmo::Render(GizmoRenderContext&) {}
void Editor::SceneTools::MeasureSceneGizmo::Render(GizmoRenderContext&) {}
Editor::SceneTools::GizmoHitResult Editor::SceneTools::MeasureSceneGizmo::HitTest(const ScenePointerEvent&)
{
    return {};
}
bool Editor::SceneTools::MeasureSceneGizmo::HandlePointerEvent(const ScenePointerEvent&, const GizmoHit&)
{
    return false;
}
void Editor::SceneTools::NavDebugGizmo::Render(GizmoRenderContext&) {}
void Editor::SceneTools::ReflectionProbeGizmo::Render(GizmoRenderContext&) {}
void Editor::SceneTools::SelectionGizmo::Render(GizmoRenderContext&) {}
void Editor::SceneTools::SplineSceneGizmo::Render(GizmoRenderContext&) {}
void Editor::SceneTools::TerrainModifierGizmo::Render(GizmoRenderContext&) {}
Mathematics::WorldRay SceneViewController::MakePointerRay(float viewX, float viewY, float viewWidth,
                                                          float viewHeight) const
{
    Editor::TestStubs::PointerRayCalls().push_back({this, viewX, viewY, viewWidth, viewHeight});
    return {};
}
void SceneViewController::SetHoverEntity(ECS::EntityHandle, bool, HoverEntitySource) {}
void SceneViewportEdits::MarkStructureChanged() {}

std::filesystem::path PolyhavenService::GetThumbnailPath(const std::string&)
{
    return {};
}
std::string PolyhavenService::GetPreferredHDRIResolution()
{
    return {};
}
std::filesystem::path PolyhavenService::FindDownloadedFile(const std::string&, const std::filesystem::path&)
{
    return {};
}
std::filesystem::path PolyhavenService::FindCachedDownloadFile(const std::string&)
{
    return {};
}
std::filesystem::path PolyhavenService::MoveDownloadToProject(const std::filesystem::path&,
                                                              const std::filesystem::path&,
                                                              const std::filesystem::path&)
{
    return {};
}
PolyhavenPlaceholderFactory::PlaceholderResult PolyhavenPlaceholderFactory::Create(
    ECS::World&, Engine::Renderer::RenderServices&, AssetManager*, const std::string&, const std::string&,
    const Mathematics::WorldPosition&, const Mathematics::WorldPosition&, const std::filesystem::path&, ECS::EntityHandle,
    bool)
{
    return {};
}
uint32_t PolyhavenDownloadManager::StartDownloadForPlaceholder(const std::string&, const std::string&,
                                                               const std::filesystem::path&, ECS::EntityHandle,
                                                               ECS::World*)
{
    return 0;
}
bool PolyhavenDownloadManager::IsDownloadingOrCompleted(const std::string&) const
{
    return false;
}
uint32_t PolyhavenDownloadManager::StartEarlyDownload(const std::string&, const std::string&,
                                                      const std::filesystem::path&)
{
    return 0;
}
uint32_t PolyhavenDownloadManager::StartHDRIDownload(const std::string&, const std::string&,
                                                     const std::filesystem::path&)
{
    return 0;
}
void PolyhavenDownloadManager::AssignPlaceholder(const std::string&, ECS::EntityHandle, ECS::World*) {}
bool PolyhavenDownloadManager::DownloadAllTextureMaps(const std::string&, const std::filesystem::path&, ECS::World&,
                                                      ECS::EntityHandle, Editor::UndoRedoService*,
                                                      Editor::EditorChangeNotifications*)
{
    return false;
}
void DownloadPillOverlay::ShowDragPill(const std::string&, const std::string&, float hostX, float hostY)
{
    Editor::TestStubs::DragPillCalls().push_back({this, hostX, hostY});
}
void DownloadPillOverlay::HideDragPill()
{
    Editor::TestStubs::HiddenPillOverlays().push_back(this);
}
void DownloadPillOverlay::SetDisplayName(const std::string&, const std::string&) {}

namespace Editor
{
Engine::Renderer::RenderServices* ResolveSceneViewRenderServices(const SceneViewController* controller,
                                                                 const EditorContext* context)
{
    if (controller && controller->GetRenderServices())
        return controller->GetRenderServices();
    return context ? context->RenderServices : nullptr;
}
bool IsHdriPath(const std::filesystem::path&)
{
    return false;
}
ECS::EntityHandle CreateSkyboxEntityFromHdri(ECS::World&, AssetManager&, const std::filesystem::path&, std::string_view,
                                             std::string_view)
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
void RunWhenAssetLoaded(AssetManager&, const GUID&, AssetLoadPriority, UIElement*, const ECS::World*,
                        std::function<void()>, std::string)
{
}
void ExportModelMaterials(const std::filesystem::path&, const GUID&, const std::vector<ECS::EntityHandle>&,
                          ECS::World&, AssetManager&)
{
}
void AppendUnorderedRootsToHierarchyEnd(ECS::World&, std::span<const ECS::EntityHandle>) {}
PrefabService::PrefabService(AssetManager& assets)
    : m_Assets(assets)
{
}
ECS::EntityHandle PrefabService::Place(ECS::World&, const std::filesystem::path&, const Components::Transform&,
                                       ECS::EntityHandle)
{
    // Reads the asset manager it holds, so clang sees the private field used in this target.
    static_cast<void>(m_Assets);
    return {};
}
SceneViewDropPoint ResolveSceneViewDropPoint(const Mathematics::WorldRay&, ECS::World&,
                                             std::span<const ECS::EntityHandle>)
{
    return {};
}
void PlaceDroppedRoot(ECS::World&, ECS::EntityHandle, const Mathematics::WorldPosition&) {}
SceneViewDropMesh PickSceneViewDropMesh(const Mathematics::WorldRay&, ECS::World&, std::span<const ECS::EntityHandle>)
{
    return {};
}
bool IsPlacedModelFile(const std::filesystem::path&)
{
    return false;
}
std::string DescribeUnplaceableFile(const std::filesystem::path&)
{
    return {};
}
std::string DescribeRefusedDrop(std::span<const std::filesystem::path>)
{
    return {};
}
void ShowSceneViewNotice(std::string) {}
bool AssignTextureToEntityMaterialSlot(ECS::World&, ECS::EntityHandle, const GUID&, std::string_view,
                                       TextureOnMeshAssignState*, const char*)
{
    return false;
}
bool AssignTextureToEntityMaterialSlot(ECS::World&, ECS::EntityHandle, const GUID&, std::string_view,
                                       TextureOnMeshAssignState*)
{
    return false;
}
void SetEntityMaterialPointer(ECS::World&, ECS::EntityHandle, const GUID&) {}
void RemoveCreatedMaterialFile(const GUID&, const std::filesystem::path&) {}
bool RewriteMaterialTextureSlot(const GUID&, std::string_view, std::string_view)
{
    return false;
}
bool ReplayTextureOnMeshAssign(ECS::World&, const TextureOnMeshAssignState&)
{
    return false;
}
} // namespace Editor
} // namespace GameEngine
