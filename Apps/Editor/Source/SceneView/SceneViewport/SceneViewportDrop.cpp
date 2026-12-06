#include "SceneView/SceneViewport/SceneViewportDrop.h"

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetCreation.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/DownloadPillOverlay.h"
#include "Assets/ModelAsset.h"
#include "Assets/Polyhaven/PolyhavenDownloadManager.h"
#include "Assets/Polyhaven/PolyhavenPlaceholderFactory.h"
#include "Assets/Polyhaven/PolyhavenService.h"
#include "Components/Name.h"
#include "Components/Rendering/LensFlareSource.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Editor/Assets/AsyncAssetHelpers.h"
#include "Editor/DragDropPayloads.h"
#include "Editor/Entities/SkyboxEntityFactory.h"
#include "Editor/Entities/SpriteEntityFactory.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "Editor/Settings/FbxImportSettings.h"
#include "EditorContext.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Mathematics/WorldRay.h"
#include "Prefabs/PrefabService.h"
#include "SceneView/SceneViewController.h"
#include "SceneView/SceneViewDropPlacement.h"
#include "SceneView/SceneViewNoticeOverlay.h"
#include "SceneView/SceneViewport/SceneViewport.h"
#include "SceneView/SceneViewport/SceneViewportDropServices.h"
#include "SceneView/SceneViewport/SceneViewportEdits.h"
#include "UI/Interaction/DragDrop/DragDropManager.h"
#include "UI/Interaction/Payload.h"
#include "UI/UIManager.h"
#include "UndoRedo/MaterialDropOnMeshCommand.h"
#include "UndoRedo/TextureDropOnMeshCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include <chrono>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine
{
namespace
{
using Clock = std::chrono::high_resolution_clock;

// The time since `start` in milliseconds, for the drop's load log line.
double MillisecondsSince(Clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

// The bookmark reference prefix of an online asset; the slug follows it.
constexpr std::string_view kOnlineBookmarkPrefix = "polyhaven:";

// Collects every entity of the drag preview (root, submeshes, anchor) so the picking ray can skip them and the
// preview does not hit itself and walk toward the camera each frame.
std::vector<ECS::EntityHandle> GatherDropPreviewEntities(
    const std::optional<Engine::Renderer::ModelEntityResult>& previewModel,
    ECS::EntityHandle previewBillboard)
{
    std::vector<ECS::EntityHandle> ignore;
    if (previewModel.has_value())
    {
        ignore.reserve(previewModel->submeshEntities.size() + 1);
        if (previewModel->rootEntity.IsValid())
            ignore.push_back(previewModel->rootEntity);
        for (ECS::EntityHandle submesh : previewModel->submeshEntities)
            ignore.push_back(submesh);
    }
    if (previewBillboard.IsValid())
        ignore.push_back(previewBillboard);
    return ignore;
}

void DestroyModelHierarchy(ECS::World& world, const Engine::Renderer::ModelEntityResult& model)
{
    if (!model.IsValid())
        return;
    // Submeshes first, then the root. A single-submesh model's root is one of
    // its submeshes; the set destroy ignores the duplicate.
    std::vector<ECS::EntityHandle> doomed = model.submeshEntities;
    doomed.push_back(model.rootEntity);
    world.DestroyEntitiesImmediate(doomed);
}

// The absolute path of the asset a bookmark names by GUID, or empty when the registry does not know it.
std::filesystem::path ResolveBookmarkAssetPath(const std::string& reference, const EditorContext* context)
{
    GUID guid(reference);
    if (guid.IsNull())
        return {};
    AssetMetadata metadata;
    if (!EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetAssetMetadata(guid, metadata) ||
        metadata.Path.empty())
        return {};
    std::filesystem::path absPath = metadata.Path;
    if (!absPath.is_absolute() && context && !context->AssetsRoot.empty())
        absPath = context->AssetsRoot / absPath;
    return absPath;
}

// The slug of an online asset bookmark, or empty for any other bookmark.
std::string OnlineBookmarkSlug(const Editor::BookmarkDragPayload& bookmark)
{
    const std::string& reference = bookmark.bookmark.Reference;
    if (!reference.starts_with(kOnlineBookmarkPrefix))
        return {};
    return reference.substr(kOnlineBookmarkPrefix.size());
}

// The project file of an online asset, empty while it has not downloaded.
struct DownloadedFile
{
    std::filesystem::path Path;
    // The early download's cached copy moved into the project's assets.
    bool MovedFromCache = false;
    // A cached copy was found and its move into the project failed.
    bool MoveFailed = false;
};

// The project's copy of an online asset, else the early download's cached copy moved into the project.
DownloadedFile FindOrMoveDownloadedFile(const std::string& slug, const std::filesystem::path& assetsRoot)
{
    DownloadedFile file{PolyhavenService::FindDownloadedFile(slug, assetsRoot)};
    if (!file.Path.empty())
        return file;
    std::filesystem::path cachedFile = PolyhavenService::FindCachedDownloadFile(slug);
    if (cachedFile.empty())
        return file;
    std::filesystem::path projectDir = assetsRoot / "Polyhaven" / slug;
    file.Path = PolyhavenService::MoveDownloadToProject(cachedFile, cachedFile.parent_path(), projectDir);
    file.MovedFromCache = !file.Path.empty();
    file.MoveFailed = !file.MovedFromCache;
    return file;
}
} // namespace

SceneViewportDrop::SceneViewportDrop(SceneViewport& pane)
    : m_Pane(pane)
{
}

SceneViewportDrop::~SceneViewportDrop()
{
    ClearDropPreviewModel();
}

const SceneViewportDropServices* SceneViewportDrop::Services() const
{
    return m_Pane.GetBinding().Drop;
}

Engine::Renderer::RenderServices* SceneViewportDrop::ResolveRenderServices() const
{
    const SceneViewportDropServices* services = Services();
    return Editor::ResolveSceneViewRenderServices(m_Pane.GetBinding().Controller,
                                                  services ? services->Context : nullptr);
}

DownloadPillOverlay* SceneViewportDrop::GetDownloadPillOverlay() const
{
    const SceneViewportDropServices* services = Services();
    return services ? services->Pills : nullptr;
}

Mathematics::Vector2 SceneViewportDrop::PillHostPoint(const Mathematics::Vector2& pointerInPane) const
{
    const SceneViewportDropServices* services = Services();
    const UIElement* host = services ? services->PillHost.Get() : nullptr;
    if (!host)
        return pointerInPane;
    return Mathematics::Vector2(pointerInPane.x + m_Pane.GetLayoutX() - host->GetLayoutX(),
                                pointerInPane.y + m_Pane.GetLayoutY() - host->GetLayoutY());
}

Mathematics::Vector2 SceneViewportDrop::DragPointerInPane(const UI::Interaction::DragDropManager& dragDrop) const
{
    return Mathematics::Vector2(dragDrop.GetLastHoverMouseX() - m_Pane.GetLayoutX(),
                                dragDrop.GetLastHoverMouseY() - m_Pane.GetLayoutY());
}

Mathematics::WorldRay SceneViewportDrop::PointerRay(const SceneViewController& controller,
                                                    const Mathematics::Vector2& pointerInPane) const
{
    return controller.MakePointerRay(pointerInPane.x, pointerInPane.y, m_Pane.GetLayoutWidth(),
                                     m_Pane.GetLayoutHeight());
}

std::vector<ECS::EntityHandle> SceneViewportDrop::PreviewEntities() const
{
    return GatherDropPreviewEntities(m_DropPreviewModel, m_DropPreviewBillboard);
}

SceneViewportEdits::DropSelection SceneViewportDrop::CaptureSelectionBefore() const
{
    const SceneViewportDropServices* services = Services();
    if (!services || !services->CaptureSelection)
        return {};
    auto [items, anchor] = services->CaptureSelection();
    return {std::move(items), anchor};
}

void SceneViewportDrop::CompleteSceneAssetDrop(ECS::World& world,
                                               const std::vector<ECS::EntityHandle>& roots,
                                               const SceneViewportEdits::DropSelection& before)
{
    const SceneViewportDropServices* services = Services();
    if (!services || !services->OnDropComplete || roots.empty())
        return;
    SceneViewportEdits edits(world, m_Pane.GetBinding());
    services->OnDropComplete(edits, roots, before.Items, before.Anchor);
}

bool SceneViewportDrop::AcceptsPayload(UI::Interaction::PayloadTypeId typeId) const
{
    if (!Services())
        return false;
    return typeId == UI::Interaction::GetPayloadTypeId<Editor::AssetPathsDragPayload>() ||
           typeId == UI::Interaction::GetPayloadTypeId<Editor::BookmarkDragPayload>() ||
           typeId == UI::Interaction::GetPayloadTypeId<Editor::OnlineAssetDragPayload>();
}

bool SceneViewportDrop::HitTestDropTarget(float x, float y, UI::Interaction::DropHit& out) const
{
    if (!m_Pane.ContainsPoint(x, y))
        return false;
    out.TargetId = 0;
    out.Location = UI::Interaction::DropLocation::OnEmptySpace;
    out.IndentDepth = 0;
    return true;
}

UI::Interaction::DropFeedback SceneViewportDrop::CanDrop(const UI::Interaction::DropRequest& request) const
{
    const SceneViewportDropServices* services = Services();
    if (!services || !services->Context || !services->Context->Assets)
        return {false, "No editor context"};
    if (!m_Pane.GetWorld())
        return {false, "No world"};

    // Bookmark drag: resolve to asset path and check if it's a model.
    if (const auto* bookmarkPayload = request.payload.TryGet<Editor::BookmarkDragPayload>())
    {
        if (bookmarkPayload->bookmark.Type != BookmarkType::Asset || bookmarkPayload->bookmark.Reference.empty())
            return {false, "Not an asset bookmark"};
        // Online asset bookmark — accept like OnlineAssetDragPayload.
        if (!OnlineBookmarkSlug(*bookmarkPayload).empty())
        {
            if (!ResolveRenderServices())
                return {false, "No render services"};
            return {true, {}};
        }
        GUID guid(bookmarkPayload->bookmark.Reference);
        if (guid.IsNull())
            return {false, "Invalid GUID"};
        AssetMetadata metadata;
        if (!EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetAssetMetadata(guid, metadata))
            return {false, "Asset not found"};
        if (metadata.Path.empty())
            return {false, "No asset path"};
        std::filesystem::path absPath = metadata.Path;
        if (!absPath.is_absolute() && !services->Context->AssetsRoot.empty())
            absPath = services->Context->AssetsRoot / absPath;
        const bool isModel = Editor::IsPlacedModelFile(absPath);
        if (isModel && !ResolveRenderServices())
            return {false, "No render services"};
        return {true, {}, isModel};
    }

    // Online asset (Polyhaven): always accept models (create placeholder if not downloaded).
    if (const auto* onlinePayload = request.payload.TryGet<Editor::OnlineAssetDragPayload>())
    {
        if (onlinePayload->slug.empty())
            return {false, "No slug"};
        if (!ResolveRenderServices())
            return {false, "No render services"};
        return {true, {}};
    }

    const auto* filesPayload = request.payload.TryGet<Editor::AssetPathsDragPayload>();
    if (!filesPayload || filesPayload->paths.empty())
        return {false, "Empty payload"};
    if (std::string refusal = Editor::DescribeRefusedDrop(filesPayload->paths); !refusal.empty())
        return {false, std::move(refusal)};
    bool needsModelPipeline = false;
    for (const auto& path : filesPayload->paths)
    {
        if (path.empty())
            continue;
        if (Editor::IsPlacedModelFile(path))
        {
            needsModelPipeline = true;
            break;
        }
    }
    if (needsModelPipeline && !ResolveRenderServices())
        return {false, "No render services"};
    // Textures show the ghost thumbnail + target-mesh highlight; models show
    // an in-world 3D preview so the ghost would be redundant.
    const bool suppressGhost = needsModelPipeline;
    return {true, {}, suppressGhost};
}

void SceneViewportDrop::PerformOnlineAssetDrop(const Editor::OnlineAssetDragPayload& online)
{
    const SceneViewportDropServices* services = Services();
    SceneViewController* controller = m_Pane.GetBinding().Controller;
    ECS::World* world = m_Pane.GetWorld();
    Engine::Renderer::RenderServices* renderServices = ResolveRenderServices();
    if (!services || !services->Context || !services->Context->Assets || !controller || !world || !renderServices ||
        online.slug.empty())
        return;
    const EditorContext& context = *services->Context;
    const SceneViewportBinding& binding = m_Pane.GetBinding();

    ClearDropPreviewModel();

    if (online.type == "hdris")
    {
        const SceneViewportEdits::DropSelection before = CaptureSelectionBefore();
        const ECS::EntityHandle skyEntity =
            Editor::CreateSkyboxEntityFromPolyhavenHdri(*world, context, online.slug, online.name,
                                                        binding.Notifications);
        if (skyEntity.IsValid())
        {
            SceneViewportEdits(*world, binding).MarkStructureChanged();
            CompleteSceneAssetDrop(*world, {skyEntity}, before);
        }
        return;
    }

    UIManager* ui = m_Pane.GetOwnerManager();
    if (!ui)
        return;
    UI::Interaction::DragDropManager* dragDrop = ui->GetDragDropManager();
    if (!dragDrop)
        return;

    const Mathematics::WorldRay ray = PointerRay(*controller, DragPointerInPane(*dragDrop));
    const Editor::SceneViewDropPoint dropPoint = Editor::ResolveSceneViewDropPoint(ray, *world, PreviewEntities());
    const Mathematics::WorldPosition worldPos = dropPoint.Position;

    const SceneViewportEdits::DropSelection before = CaptureSelectionBefore();

    // Build entries list.
    std::vector<Editor::OnlineAssetEntry> items;
    if (!online.entries.empty())
        items = online.entries;
    else
        items.push_back({online.slug, online.name});

    auto& assets = *context.Assets;
    // New entities only. The drop's undo command deletes these roots and their subtrees,
    // so an existing mesh that received textures must never be listed here.
    std::vector<ECS::EntityHandle> droppedRoots;
    bool texturedExistingMesh = false;

    // Texture drop: check if dropping on mesh and assign to material slot.
    const bool isTextureDrop = (online.type == "textures");
    const Editor::SceneViewDropMesh dropMesh =
        isTextureDrop ? Editor::PickSceneViewDropMesh(ray, *world, PreviewEntities()) : Editor::SceneViewDropMesh{};
    if (isTextureDrop ? dropMesh.Pending : dropPoint.OnPendingMesh)
    {
        Editor::ShowSceneViewNotice(Editor::kDropOnPendingMeshNotice);
        return;
    }
    const ECS::EntityHandle hitEntity = dropMesh.Entity;
    const bool onMesh = hitEntity.IsValid();

    for (const auto& item : items)
    {
        if (item.slug.empty())
        {
            Logger::Log::Warning("SceneViewportDrop::PerformOnlineAssetDrop: skipping entry with empty slug");
            continue;
        }

        const DownloadedFile downloaded = FindOrMoveDownloadedFile(item.slug, context.AssetsRoot);
        if (downloaded.MoveFailed)
            Logger::Log::Warning("SceneViewportDrop: MoveDownloadToProject failed for '{}'", item.slug);
        const std::filesystem::path& mainFilePath = downloaded.Path;
        if (!mainFilePath.empty())
        {
            GUID assetGuid = assets.ResolveAssetGuid(mainFilePath);
            if (!assetGuid.IsNull())
            {
                const auto dropStart = Clock::now();

                const auto loadStart = Clock::now();
                SharedPtr<Asset> asset = assets.GetAsset(assetGuid);
                if (!asset)
                {
                    // Not loaded yet: the model appears, and the drop is recorded, once it
                    // lands; the drop never waits for the import.
                    ECS::World* worldPtr = world;
                    Editor::RunWhenAssetLoaded(assets, assetGuid, AssetLoadPriority::High, &m_Pane, worldPtr,
                        [this, renderServices, worldPtr, assetGuid, mainFilePath, name = item.name, worldPos, before]()
                        { SpawnDeferredModelDrop(worldPtr, renderServices, assetGuid, mainFilePath, name, worldPos, before); },
                        mainFilePath.filename().string());
                    continue;
                }
                const double loadMs = MillisecondsSince(loadStart);

                auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
                if (modelAsset && modelAsset->IsLoaded())
                {
                    // Only create the model entity if all textures are loaded.
                    bool texturesReady = true;
                    for (const auto& image : modelAsset->GetEmbeddedImages())
                    {
                        if (!image.HasContent())
                        {
                            texturesReady = false;
                            break;
                        }
                    }
                    if (texturesReady)
                    {
                        const auto createStart = Clock::now();
                        auto result = Engine::Renderer::ModelEntityFactory::CreateFromModel(
                            *renderServices, *world, *modelAsset, assetGuid, item.name, Editor::GetFbxModelEntityFactoryOptions(mainFilePath));
                        const double createMs = MillisecondsSince(createStart);

                        if (result.IsValid())
                        {
                            const auto exportStart = Clock::now();
                            Editor::ExportModelMaterials(mainFilePath, assetGuid, result.submeshEntities, *world, assets);
                            const double exportMs = MillisecondsSince(exportStart);

                            Logger::Log::Info(
                                "[ModelLoad] SceneDrop(Polyhaven) '{}': TOTAL {:.1f}ms | assetLoad {:.1f}ms | create {:.1f}ms | exportMats {:.1f}ms",
                                item.slug, MillisecondsSince(dropStart), loadMs, createMs, exportMs);
                            Editor::PlaceDroppedRoot(*world, result.rootEntity, worldPos);
                            Editor::AppendUnorderedRootsToHierarchyEnd(
                                *world, std::span(&result.rootEntity, 1));
                            droppedRoots.push_back(result.rootEntity);
                            continue;
                        }
                        Logger::Log::Warning("SceneViewportDrop: CreateFromModel failed for '{}'", item.slug);
                    }
                    else
                    {
                        Logger::Log::Info("SceneViewportDrop: textures not ready for '{}', creating placeholder", item.slug);
                    }
                }
                else
                {
                    Logger::Log::Warning("SceneViewportDrop: model load failed for '{}' (asset={}, cast={}, loaded={})",
                        item.slug, asset ? "yes" : "null",
                        modelAsset ? "yes" : "fail",
                        modelAsset ? (modelAsset->IsLoaded() ? "yes" : "no") : "n/a");
                }
            }
            else
            {
                Logger::Log::Warning("SceneViewportDrop: ResolveAssetGuid returned null for '{}' (path={})",
                    item.slug, mainFilePath.string());
            }
            // Model loading failed — fall through to placeholder creation.
        }

        // Texture drop on mesh: assign to material slot if already downloaded,
        // or start download and assign on completion if not yet downloaded.
        if (isTextureDrop && onMesh && hitEntity.IsValid())
        {
            if (!mainFilePath.empty())
            {
                // Already downloaded — assign all PBR texture maps from the directory.
                std::filesystem::path textureDir = mainFilePath.parent_path();
                int assignedCount = 0;

                struct MapSlotMapping { const char* suffix; const char* slot; };
                static const MapSlotMapping kMappings[] = {
                    {"_diffuse_", "albedoMap"},
                    {"_nor_gl_", "normalMap"},
                    {"_rough_", "roughnessMap"},      // Separate roughness (shader combines)
                    {"_metallic_", "metallicMap"},      // Separate metallic (shader combines)
                    {"_ao_", "aoMap"},
                    {"_arm_", "aoMap"}, // AO/Roughness/Metallic combined - use as AO
                };

                std::error_code error;
                for (const auto& entry : std::filesystem::directory_iterator(textureDir, error))
                {
                    if (!entry.is_regular_file(error)) continue;
                    std::string fileName = entry.path().filename().string();
                    for (const auto& mapping : kMappings)
                    {
                        if (fileName.find(mapping.suffix) != std::string::npos)
                        {
                            GUID textureGuid = assets.ResolveAssetGuid(entry.path());
                            if (!textureGuid.IsNull())
                            {
                                auto command = std::make_unique<Editor::TextureDropOnMeshCommand>(
                                    "Assign PBR Texture", world, hitEntity, textureGuid, mapping.slot,
                                    std::string(),
                                    binding.OnDirty,
                                    binding.Notifications);
                                if (auto* undo = binding.Undo)
                                    undo->Execute(std::move(command));
                                else
                                    command->Do();
                                assignedCount++;
                            }
                            break;
                        }
                    }
                }

                if (assignedCount > 0)
                {
                    Logger::Log::Info("SceneViewportDrop: assigned {} PBR texture maps for '{}' to mesh entity {}",
                        assignedCount, item.slug, hitEntity.ToString());

                    if (binding.OnDirty)
                        binding.OnDirty();

                    texturedExistingMesh = true;
                    continue;
                }
            }
            else
            {
                // Not downloaded yet — start download and assign on completion.
                Logger::Log::Info("SceneViewportDrop: Polyhaven texture '{}' not downloaded, starting download for mesh assignment",
                    item.slug);

                if (context.DownloadManager)
                {
                    // Download all PBR texture maps (normal, roughness, metallic, AO, etc.)
                    std::filesystem::path destDir = context.AssetsRoot / "Polyhaven" / item.slug;
                    context.DownloadManager->DownloadAllTextureMaps(
                        item.slug, destDir, *world, hitEntity, binding.Undo, binding.Notifications);
                }

                // The texture is assigned to the existing mesh when the download completes.
                texturedExistingMesh = true;
                continue;
            }
        }

        // Not downloaded or model load failed — create a placeholder billboard entity.
        auto cameraPose = controller->GetCameraPose();
        std::filesystem::path thumbPath = PolyhavenService::GetThumbnailPath(item.slug);
        auto placeholderResult = PolyhavenPlaceholderFactory::Create(
            *world, *renderServices, context.Assets, item.slug, online.type,
            worldPos, cameraPose.Position, thumbPath);

        if (placeholderResult.entity.IsValid())
        {
            Logger::Log::Info("SceneViewportDrop: created placeholder for '{}' at ({:.1f}, {:.1f}, {:.1f})",
                item.slug, worldPos.X, worldPos.Y, worldPos.Z);
            droppedRoots.push_back(placeholderResult.entity);

            if (context.DownloadManager)
            {
                // If an early download is already running, attach the placeholder to it.
                // Otherwise start a fresh download to project assets.
                if (context.DownloadManager->IsDownloadingOrCompleted(item.slug))
                    context.DownloadManager->AssignPlaceholder(item.slug, placeholderResult.entity, world);
                else
                    context.DownloadManager->StartDownloadForPlaceholder(
                        item.slug, online.type, context.AssetsRoot,
                        placeholderResult.entity, world);

                // Hide the placeholder billboard; the download manager's pill overlay
                // shows this download until the model lands, under the name recorded here.
                if (world->HasComponent<Components::MeshRenderer>(placeholderResult.entity))
                    ECS::Entity(world, placeholderResult.entity).SetEnabled<Components::MeshRenderer>(false);
                if (DownloadPillOverlay* pills = GetDownloadPillOverlay())
                    pills->SetDisplayName(item.slug, item.name.empty() ? item.slug : item.name);
            }
        }
        else
        {
            Logger::Log::Warning("SceneViewportDrop: placeholder creation failed for '{}'", item.slug);
        }
    }

    SceneViewportEdits(*world, binding).MarkStructureChanged();

    // Invalidate download cache so the asset browser shows blue text for newly downloaded items.
    if (context.DownloadManager)
        if (auto cb = context.DownloadManager->GetOnDownloadFinished())
            cb();

    if (droppedRoots.empty() && !texturedExistingMesh)
        Logger::Log::Warning("SceneViewportDrop: PerformDrop produced no entities for '{}' ({} items)",
            online.slug, items.size());

    CompleteSceneAssetDrop(*world, droppedRoots, before);
}

void SceneViewportDrop::PerformDrop(const UI::Interaction::DropRequest& request)
{
    const SceneViewportBinding& binding = m_Pane.GetBinding();
    if (binding.Undo)
        binding.Undo->CommitPendingEdit();
    const SceneViewportDropServices* services = Services();
    SceneViewController* controller = binding.Controller;
    if (!services || !services->Context || !services->Context->Assets || !controller)
        return;
    const EditorContext& context = *services->Context;
    // A drop is a pointer action in the pane: the pane becomes the host's active pane, as a press does.
    m_Pane.Activate();

    // Online asset (Polyhaven): create placeholder or load if already downloaded.
    if (const auto* onlinePayload = request.payload.TryGet<Editor::OnlineAssetDragPayload>())
    {
        PerformOnlineAssetDrop(*onlinePayload);
        return;
    }

    // Bookmark drag: resolve to asset path and treat as an asset drop.
    // Online asset bookmarks (polyhaven:slug) drop as an online model.
    Editor::AssetPathsDragPayload bookmarkAsPaths;
    const auto* payload = request.payload.TryGet<Editor::AssetPathsDragPayload>();
    if (!payload)
    {
        if (const auto* bookmarkPayload = request.payload.TryGet<Editor::BookmarkDragPayload>())
        {
            if (bookmarkPayload->bookmark.Type == BookmarkType::Asset && !bookmarkPayload->bookmark.Reference.empty())
            {
                if (const std::string slug = OnlineBookmarkSlug(*bookmarkPayload); !slug.empty())
                {
                    Editor::OnlineAssetDragPayload syntheticOnline;
                    syntheticOnline.slug = slug;
                    syntheticOnline.name = bookmarkPayload->bookmark.Name;
                    syntheticOnline.type = "models";
                    syntheticOnline.entries.push_back({slug, bookmarkPayload->bookmark.Name});
                    PerformOnlineAssetDrop(syntheticOnline);
                    return;
                }

                std::filesystem::path absPath = ResolveBookmarkAssetPath(bookmarkPayload->bookmark.Reference, &context);
                if (!absPath.empty())
                {
                    bookmarkAsPaths.paths.push_back(std::move(absPath));
                    payload = &bookmarkAsPaths;
                }
            }
        }
    }
    if (!payload)
        return;

    ECS::World* world = m_Pane.GetWorld();
    if (!world)
        return;

    ClearDropPreviewModel();

    UIManager* ui = m_Pane.GetOwnerManager();
    if (!ui)
        return;
    UI::Interaction::DragDropManager* dragDrop = ui->GetDragDropManager();
    if (!dragDrop)
        return;

    const Mathematics::WorldRay ray = PointerRay(*controller, DragPointerInPane(*dragDrop));
    const Editor::SceneViewDropPoint dropPoint = Editor::ResolveSceneViewDropPoint(ray, *world, PreviewEntities());
    const Mathematics::WorldPosition worldPos = dropPoint.Position;

    auto& assets = *context.Assets;

    // Single texture drop: assign to the mesh under the cursor (fast path) or
    // spawn a textured plane "sprite" at the drop position with the texture's
    // aspect ratio when the drop lands on empty space.
    if (payload->paths.size() == 1 && !payload->paths[0].empty())
    {
        const std::filesystem::path& filePath = payload->paths[0];
        if (Editor::IsHdriPath(filePath))
        {
            const SceneViewportEdits::DropSelection before = CaptureSelectionBefore();
            ECS::EntityHandle skyEntity = Editor::CreateSkyboxEntityFromHdri(*world, assets, filePath);
            if (skyEntity.IsValid())
            {
                SceneViewportEdits(*world, binding).MarkStructureChanged();
                CompleteSceneAssetDrop(*world, {skyEntity}, before);
            }
            return;
        }

        const AssetType assetType = GetAssetTypeFromExtension(filePath.extension().string());
        if (assetType == AssetType::Material)
        {
            const Editor::SceneViewDropMesh dropMesh = Editor::PickSceneViewDropMesh(ray, *world, PreviewEntities());
            if (dropMesh.Pending)
            {
                Editor::ShowSceneViewNotice(Editor::kDropOnPendingMeshNotice);
                return;
            }
            const ECS::EntityHandle hitEntity = dropMesh.Entity;
            const bool onMesh = hitEntity.IsValid();
            if (onMesh)
            {
                const GUID materialGuid = assets.ResolveAssetGuid(filePath);
                if (!materialGuid.IsNull())
                {
                    if (!assets.GetAsset(materialGuid))
                        assets.LoadAsset(materialGuid, AssetLoadResultCallback{});

                    auto command = std::make_unique<Editor::MaterialDropOnMeshCommand>(
                        "Assign Material", world, hitEntity, materialGuid,
                        binding.OnDirty,
                        binding.Notifications);
                    if (auto* undo = binding.Undo)
                        undo->Execute(std::move(command));
                    else
                        command->Do();
                }
            }
            return;
        }

        if (assetType == AssetType::Texture)
        {
            const Editor::SceneViewDropMesh dropMesh = Editor::PickSceneViewDropMesh(ray, *world, PreviewEntities());
            if (dropMesh.Pending)
            {
                Editor::ShowSceneViewNotice(Editor::kDropOnPendingMeshNotice);
                return;
            }
            const ECS::EntityHandle hitEntity = dropMesh.Entity;
            const bool onMesh = hitEntity.IsValid();

            if (onMesh)
            {
                const GUID textureGuid = assets.ResolveAssetGuid(filePath);
                if (!textureGuid.IsNull())
                {
                    auto command = std::make_unique<Editor::TextureDropOnMeshCommand>(
                        "Assign Texture", world, hitEntity, textureGuid, "albedoMap", std::string(),
                        binding.OnDirty,
                        binding.Notifications);
                    if (auto* undo = binding.Undo)
                        undo->Execute(std::move(command));
                    else
                        command->Do();
                    return;
                }
            }
            else if (Engine::Renderer::RenderServices* renderServices = ResolveRenderServices())
            {
                const bool is2D = controller->Is2DMode();
                const GUID textureGuid = assets.ResolveAssetGuid(filePath);
                if (!textureGuid.IsNull() && !assets.IsAssetLoaded(textureGuid))
                {
                    // The sprite is sized from the texture: a texture not loaded yet becomes its
                    // sprite, and the drop is recorded, once the load lands; never waited for here.
                    const SceneViewportEdits::DropSelection before = CaptureSelectionBefore();
                    ECS::World* worldPtr = world;
                    Editor::RunWhenAssetLoaded(assets, textureGuid, AssetLoadPriority::High, &m_Pane, worldPtr,
                        [this, renderServices, worldPtr, filePath, worldPos, is2D, before]()
                        {
                            if (m_Pane.GetWorld() != worldPtr)
                                return;
                            const ECS::EntityHandle sprite = Editor::CreateSpriteEntityFromTexture(
                                *worldPtr, *renderServices, EngineCore::GetInstance().GetAssetManager(), filePath,
                                worldPos - Mathematics::WorldPosition{}, is2D);
                            if (sprite.IsValid())
                                CompleteDeferredDrop(*worldPtr, sprite, before);
                        },
                        filePath.filename().string());
                    return;
                }
                ECS::EntityHandle sprite = Editor::CreateSpriteEntityFromTexture(
                    *world, *renderServices, assets, filePath, worldPos - Mathematics::WorldPosition{}, is2D);
                if (sprite.IsValid())
                {
                    const SceneViewportEdits::DropSelection before = CaptureSelectionBefore();
                    SceneViewportEdits(*world, binding).MarkStructureChanged();
                    CompleteSceneAssetDrop(*world, {sprite}, before);
                    return;
                }
            }
        }
    }

    // Models, prefabs and lens flares are placed at the drop point: not on a stand-in for a mesh.
    if (dropPoint.OnPendingMesh)
    {
        Editor::ShowSceneViewNotice(Editor::kDropOnPendingMeshNotice);
        return;
    }

    const SceneViewportEdits::DropSelection before = CaptureSelectionBefore();

    std::vector<ECS::EntityHandle> droppedRoots;
    droppedRoots.reserve(payload->paths.size());

    for (const auto& absPath : payload->paths)
    {
        if (absPath.empty())
            continue;

        const std::string ext = absPath.extension().string();
        const AssetType assetType = GetAssetTypeFromExtension(ext);
        if (assetType == AssetType::LensFlareDefinition)
        {
            const GUID flareGuid = assets.ResolveAssetGuid(absPath);
            if (flareGuid.IsNull())
                continue;

            ECS::EntityHandle flareEntity = world->CreateEntity();
            if (!flareEntity.IsValid())
                continue;

            world->AddComponentImmediate(flareEntity, Components::MakeName(absPath.stem().string()));

            Components::Transform transform{};
            transform.Position = worldPos;
            world->AddComponentImmediate(flareEntity, transform);

            Components::LensFlareSource source{};
            source.Flare.Set(flareGuid);
            world->AddComponentImmediate(flareEntity, source);
            Editor::AppendUnorderedRootsToHierarchyEnd(*world, std::span(&flareEntity, 1));
            droppedRoots.push_back(flareEntity);
            continue;
        }

        const bool isModel = Editor::IsPlacedModelFile(absPath);

        if (isModel)
        {
            Engine::Renderer::RenderServices* renderServices = ResolveRenderServices();
            if (!renderServices)
                continue;

            const GUID assetGuid = assets.ResolveAssetGuid(absPath);
            if (assetGuid.IsNull())
                continue;

            // A loaded model joins this drop. One not loaded yet is spawned and recorded as its own drop when its
            // load lands, unless the pane is gone or bound to another world by then.
            if (assets.IsAssetLoaded(assetGuid))
            {
                const ECS::EntityHandle root =
                    SpawnDroppedModel(*world, *renderServices, assetGuid, absPath, absPath.stem().string(), worldPos);
                if (root.IsValid())
                    droppedRoots.push_back(root);
                continue;
            }
            ECS::World* worldPtr = world;
            Editor::RunWhenAssetLoaded(assets, assetGuid, AssetLoadPriority::High, &m_Pane, worldPtr,
                [this, renderServices, worldPtr, assetGuid, absPath, worldPos, before]()
                {
                    SpawnDeferredModelDrop(worldPtr, renderServices, assetGuid, absPath, absPath.stem().string(), worldPos,
                                           before);
                },
                absPath.filename().string());
            continue;
        }

        if (assetType == AssetType::Prefab)
        {
            Components::Transform at{};
            at.SetIdentity();
            at.Position = worldPos;
            const ECS::EntityHandle root = Editor::PrefabService(assets).Place(*world, absPath, at, {});
            if (root.IsValid())
                droppedRoots.push_back(root);
            continue;
        }

        Editor::ShowSceneViewNotice(Editor::DescribeUnplaceableFile(absPath));
    }

    SceneViewportEdits(*world, binding).MarkStructureChanged();

    // The undo step is recorded before the drop returns, so it comes before the edits that follow the drop.
    CompleteSceneAssetDrop(*world, droppedRoots, before);
}

void SceneViewportDrop::SpawnDeferredModelDrop(ECS::World* world, Engine::Renderer::RenderServices* renderServices,
                                               const GUID& modelGuid, const std::filesystem::path& modelPath,
                                               const std::string& name, const Mathematics::WorldPosition& worldPos,
                                               const SceneViewportEdits::DropSelection& before)
{
    if (!world || !renderServices || m_Pane.GetWorld() != world)
        return;
    const ECS::EntityHandle root = SpawnDroppedModel(*world, *renderServices, modelGuid, modelPath, name, worldPos);
    if (root.IsValid())
        CompleteDeferredDrop(*world, root, before);
}

ECS::EntityHandle SceneViewportDrop::SpawnDroppedModel(ECS::World& world,
                                                       Engine::Renderer::RenderServices& renderServices,
                                                       const GUID& modelGuid, const std::filesystem::path& modelPath,
                                                       const std::string& name,
                                                       const Mathematics::WorldPosition& worldPos)
{
    if (Editor::UndoRedoService* undo = m_Pane.GetBinding().Undo)
        undo->CommitPendingEdit();
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    SharedPtr<Asset> asset = assets.GetAsset(modelGuid);
    auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
    if (!modelAsset || !modelAsset->IsLoaded())
    {
        Logger::Log::Warning("SceneViewportDrop: dropped model '{}' did not load; nothing was added",
                             modelPath.string());
        return {};
    }
    auto result = Engine::Renderer::ModelEntityFactory::CreateFromModel(
        renderServices, world, *modelAsset, modelGuid, name, Editor::GetFbxModelEntityFactoryOptions(modelPath));
    if (!result.IsValid())
        return {};
    Editor::ExportModelMaterials(modelPath, modelGuid, result.submeshEntities, world, assets);
    Editor::PlaceDroppedRoot(world, result.rootEntity, worldPos);
    Editor::AppendUnorderedRootsToHierarchyEnd(world, std::span(&result.rootEntity, 1));
    return result.rootEntity;
}

void SceneViewportDrop::CompleteDeferredDrop(ECS::World& world, ECS::EntityHandle root,
                                             const SceneViewportEdits::DropSelection& before)
{
    SceneViewportEdits(world, m_Pane.GetBinding()).MarkStructureChanged();
    CompleteSceneAssetDrop(world, {root}, before);
}

bool SceneViewportDrop::PollDragPreviewDownload()
{
    // Nothing to do if no billboard preview is active.
    if (!m_DropPreviewBillboard.IsValid() || m_DropPreviewOnlineSlug.empty())
        return false;
    const SceneViewportDropServices* services = Services();
    if (!services || !services->Context || !services->Context->Assets)
        return false;
    const EditorContext& context = *services->Context;

    const DownloadedFile downloaded = FindOrMoveDownloadedFile(m_DropPreviewOnlineSlug, context.AssetsRoot);
    const std::filesystem::path& mainFile = downloaded.Path;
    const bool movedFromCache = downloaded.MovedFromCache;
    if (mainFile.empty())
        return false;

    Engine::Renderer::RenderServices* renderServices = ResolveRenderServices();
    ECS::World* world = m_Pane.GetWorld();
    if (!renderServices || !world)
        return movedFromCache;

    auto& assets = *context.Assets;
    GUID assetGuid = assets.ResolveAssetGuid(mainFile);
    if (assetGuid.IsNull())
        return movedFromCache;

    // Read position and slug from current billboard before attempting model load.
    Mathematics::WorldPosition worldPos{};
    if (auto* transform = world->GetComponent<Components::Transform>(m_DropPreviewBillboard))
    {
        worldPos = transform->GetPosition();
    }
    const std::string savedSlug = m_DropPreviewOnlineSlug;

    // Load the model BEFORE destroying the billboard, so we don't leave a
    // gap if the model fails to load. A model not loaded yet is requested
    // and picked up by a later poll; the poll never waits for the import.
    SharedPtr<Asset> asset = assets.GetAsset(assetGuid);
    if (!asset)
    {
        (void)assets.LoadAssetAsync(assetGuid, AssetLoadPriority::High);
        return movedFromCache;
    }
    auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
    if (!modelAsset || !modelAsset->IsLoaded())
        return movedFromCache;

    // Don't show 3D preview until all textures are loaded — keep billboard.
    // Unload the asset so the next poll reloads from disk (textures may have
    // just been written by the download thread).
    for (const auto& image : modelAsset->GetEmbeddedImages())
    {
        if (!image.HasContent())
        {
            assets.UnloadAssetAsync(assetGuid).wait();
            return movedFromCache;
        }
    }

    const std::string name = std::string("(Preview) ") + savedSlug;
    auto created = Engine::Renderer::ModelEntityFactory::CreateFromModel(
        *renderServices, *world, *modelAsset, assetGuid, name, Editor::GetFbxModelEntityFactoryOptions(mainFile));
    if (!created.IsValid())
        return movedFromCache;

    // Model created successfully — now destroy the old billboard.
    ClearDropPreviewModel();

    m_DropPreviewModel = std::move(created);
    m_DropPreviewAssetGuid = assetGuid;
    Editor::PlaceDroppedRoot(*world, m_DropPreviewModel->rootEntity, worldPos);
    return movedFromCache;
}

void SceneViewportDrop::ClearDropPreviewModel()
{
    ECS::World* world = m_Pane.GetWorld();
    if (m_DropPreviewModel.has_value() && world)
        DestroyModelHierarchy(*world, *m_DropPreviewModel);
    m_DropPreviewModel.reset();
    m_DropPreviewAssetGuid = {};

    if (m_DropPreviewBillboard.IsValid() && world)
        world->DestroyEntityImmediate(m_DropPreviewBillboard);
    m_DropPreviewBillboard = {};
    m_DropPreviewOnlineSlug.clear();
    // The drag pill lives exactly as long as the online-asset preview anchor.
    if (DownloadPillOverlay* pills = GetDownloadPillOverlay())
        pills->HideDragPill();

    if (m_DropTargetHighlight.IsValid())
    {
        if (SceneViewController* controller = m_Pane.GetBinding().Controller)
            controller->SetHoverEntity({});
    }
    m_DropTargetHighlight = {};
}

void SceneViewportDrop::SetDropPreview(const UI::Interaction::DropPreviewState& state)
{
    if (!state.Visible || !state.Allowed)
    {
        // Also retires the drag pill. A dropped download is shown by the download
        // manager's pill overlay until the model replaces the placeholder.
        ClearDropPreviewModel();
        return;
    }
    const SceneViewportDropServices* services = Services();
    SceneViewController* controller = m_Pane.GetBinding().Controller;
    if (!controller || !services || !services->Context || !services->Context->Assets)
    {
        ClearDropPreviewModel();
        return;
    }

    UIManager* ui = m_Pane.GetOwnerManager();
    if (!ui)
    {
        ClearDropPreviewModel();
        return;
    }
    UI::Interaction::DragDropManager* dragDrop = ui->GetDragDropManager();
    if (!dragDrop || !dragDrop->IsDragging())
    {
        ClearDropPreviewModel();
        return;
    }

    const auto& payload = dragDrop->GetPayload();

    // Online asset (Polyhaven): show 3D model if downloaded, billboard if not.
    if (const auto* onlinePayload = payload.TryGet<Editor::OnlineAssetDragPayload>())
    {
        SetOnlineAssetDropPreview(*dragDrop, *controller, *onlinePayload);
        return;
    }

    const auto* pathsPayload = payload.TryGet<Editor::AssetPathsDragPayload>();
    if (pathsPayload)
    {
        SetAssetFilesDropPreview(*dragDrop, *controller, pathsPayload->paths);
        return;
    }

    // A bookmark previews as the asset it names. Online asset bookmarks show the download preview.
    const auto* bookmarkPayload = payload.TryGet<Editor::BookmarkDragPayload>();
    if (!bookmarkPayload || bookmarkPayload->bookmark.Type != BookmarkType::Asset || bookmarkPayload->bookmark.Reference.empty())
    {
        ClearDropPreviewModel();
        return;
    }
    if (const std::string slug = OnlineBookmarkSlug(*bookmarkPayload); !slug.empty())
    {
        SetOnlineBookmarkDropPreview(*dragDrop, *controller, slug, bookmarkPayload->bookmark.Name);
        return;
    }
    std::filesystem::path absPath = ResolveBookmarkAssetPath(bookmarkPayload->bookmark.Reference, services->Context);
    if (absPath.empty())
    {
        ClearDropPreviewModel();
        return;
    }
    SetAssetFilesDropPreview(*dragDrop, *controller, {std::move(absPath)});
}

void SceneViewportDrop::SetOnlineAssetDropPreview(UI::Interaction::DragDropManager& dragDrop,
                                                  SceneViewController& controller,
                                                  const Editor::OnlineAssetDragPayload& online)
{
    const EditorContext& context = *Services()->Context;
    if (online.slug.empty())
    {
        ClearDropPreviewModel();
        return;
    }

    if (online.type == "hdris")
    {
        ClearDropPreviewModel();
        if (context.DownloadManager)
        {
            context.DownloadManager->StartHDRIDownload(online.slug, "1k", context.AssetsRoot);
            const std::string preferred = PolyhavenService::GetPreferredHDRIResolution();
            if (preferred != "1k")
                context.DownloadManager->StartHDRIDownload(online.slug, preferred, context.AssetsRoot);
        }
        dragDrop.SetDisplayLabel((online.name.empty() ? online.slug : online.name) + " (HDRI skybox)");
        return;
    }

    Engine::Renderer::RenderServices* renderServices = ResolveRenderServices();
    ECS::World* world = m_Pane.GetWorld();
    if (!renderServices || !world)
    {
        ClearDropPreviewModel();
        return;
    }

    const Mathematics::Vector2 pointer = DragPointerInPane(dragDrop);
    const Mathematics::WorldRay ray = PointerRay(controller, pointer);
    const Editor::SceneViewDropPoint dropPoint = Editor::ResolveSceneViewDropPoint(ray, *world, PreviewEntities());
    const Mathematics::WorldPosition worldPos = dropPoint.Position;

    // Polyhaven texture: highlight the mesh under cursor as drop target.
    // Polyhaven model: show outline on hover target.
    // A mesh still being prepared for picking highlights by its bounds; the drop refuses it.
    const ECS::EntityHandle hoverEntity = Editor::PickSceneViewDropMesh(ray, *world, PreviewEntities()).Entity;
    if (hoverEntity.IsValid())
    {
        if (hoverEntity != m_DropTargetHighlight)
        {
            m_DropTargetHighlight = hoverEntity;
            controller.SetHoverEntity(hoverEntity);
        }
    }
    else if (m_DropTargetHighlight.IsValid())
    {
        m_DropTargetHighlight = {};
        controller.SetHoverEntity({});
    }

    // Check project assets first, then temp cache for completed early downloads.
    const std::filesystem::path mainFile = FindOrMoveDownloadedFile(online.slug, context.AssetsRoot).Path;
    if (!mainFile.empty())
    {
        auto& assets = *context.Assets;
        GUID assetGuid = assets.ResolveAssetGuid(mainFile);
        if (!assetGuid.IsNull())
        {
            if (!m_DropPreviewModel.has_value() || m_DropPreviewAssetGuid != assetGuid)
            {
                ClearDropPreviewModel();

                // A model not loaded yet is requested; the preview appears on a
                // later hover update once it has loaded, without waiting here.
                SharedPtr<Asset> asset = assets.GetAsset(assetGuid);
                if (!asset)
                {
                    (void)assets.LoadAssetAsync(assetGuid, AssetLoadPriority::High);
                    return;
                }
                auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
                if (!modelAsset || !modelAsset->IsLoaded())
                    return;

                // Don't show 3D preview until all textures are loaded.
                for (const auto& image : modelAsset->GetEmbeddedImages())
                {
                    if (!image.HasContent())
                        return; // textures not ready — keep billboard
                }

                const std::string name = std::string("(Preview) ") + online.slug;
                auto created = Engine::Renderer::ModelEntityFactory::CreateFromModel(
                    *renderServices, *world, *modelAsset, assetGuid, name, Editor::GetFbxModelEntityFactoryOptions(mainFile));
                if (!created.IsValid())
                    return;
                m_DropPreviewModel = std::move(created);
                m_DropPreviewAssetGuid = assetGuid;

                // Update ghost label to show the asset is ready.
                dragDrop.SetDisplayLabel(online.name.empty() ? online.slug : online.name);
            }

            if (m_DropPreviewModel.has_value() && m_DropPreviewModel->IsValid())
                Editor::PlaceDroppedRoot(*world, m_DropPreviewModel->rootEntity, worldPos);
        }
        else
        {
            ClearDropPreviewModel();
        }
        return;
    }

    // The screen-space download pill (below) is the sole download indicator;
    // clear the drag ghost label so the two do not duplicate each other.
    dragDrop.SetDisplayLabel("");

    // Start downloading early (to temp cache) so it's ready by the time the user drops.
    if (context.DownloadManager)
        context.DownloadManager->StartEarlyDownload(online.slug, online.type, context.AssetsRoot);

    // Not downloaded: show billboard placeholder at drop position.
    if (!m_DropPreviewBillboard.IsValid() || m_DropPreviewOnlineSlug != online.slug)
    {
        ClearDropPreviewModel();

        auto cameraPose = controller.GetCameraPose();
        std::filesystem::path thumbPath = PolyhavenService::GetThumbnailPath(online.slug);
        auto previewResult = PolyhavenPlaceholderFactory::Create(
            *world, *renderServices, context.Assets, online.slug, "models",
            worldPos, cameraPose.Position, thumbPath, {}, false);
        m_DropPreviewBillboard = previewResult.entity;
        m_DropPreviewOnlineSlug = online.slug;
        // Hide the world-space plane; the screen-space pill is the visual now.
        if (world->HasComponent<Components::MeshRenderer>(m_DropPreviewBillboard))
            ECS::Entity(world, m_DropPreviewBillboard).SetEnabled<Components::MeshRenderer>(false);
    }
    else
    {
        // Keep the invisible anchor tracking the drop position.
        Editor::PlaceDroppedRoot(*world, m_DropPreviewBillboard, worldPos);
    }

    // Screen-space download progress pill at the cursor (replaces the plane).
    if (DownloadPillOverlay* pills = GetDownloadPillOverlay())
    {
        const Mathematics::Vector2 pillPoint = PillHostPoint(pointer);
        pills->ShowDragPill(online.slug, online.name.empty() ? online.slug : online.name, pillPoint.x, pillPoint.y);
    }
}

void SceneViewportDrop::SetOnlineBookmarkDropPreview(UI::Interaction::DragDropManager& dragDrop,
                                                     SceneViewController& controller, const std::string& slug,
                                                     const std::string& name)
{
    const EditorContext& context = *Services()->Context;
    Engine::Renderer::RenderServices* renderServices = ResolveRenderServices();
    ECS::World* world = m_Pane.GetWorld();
    if (!renderServices || !world)
    {
        ClearDropPreviewModel();
        return;
    }

    const Mathematics::Vector2 pointer = DragPointerInPane(dragDrop);
    const Editor::SceneViewDropPoint dropPoint =
        Editor::ResolveSceneViewDropPoint(PointerRay(controller, pointer), *world, PreviewEntities());
    const Mathematics::WorldPosition worldPos = dropPoint.Position;

    if (context.DownloadManager)
        context.DownloadManager->StartEarlyDownload(slug, "models", context.AssetsRoot);

    dragDrop.SetDisplayLabel("");

    if (!m_DropPreviewBillboard.IsValid() || m_DropPreviewOnlineSlug != slug)
    {
        ClearDropPreviewModel();
        auto cameraPose = controller.GetCameraPose();
        std::filesystem::path thumbPath = PolyhavenService::GetThumbnailPath(slug);
        auto previewResult = PolyhavenPlaceholderFactory::Create(
            *world, *renderServices, context.Assets, slug, "models",
            worldPos, cameraPose.Position, thumbPath, {}, false);
        m_DropPreviewBillboard = previewResult.entity;
        m_DropPreviewOnlineSlug = slug;
        if (world->HasComponent<Components::MeshRenderer>(m_DropPreviewBillboard))
            ECS::Entity(world, m_DropPreviewBillboard).SetEnabled<Components::MeshRenderer>(false);
    }
    else
    {
        Editor::PlaceDroppedRoot(*world, m_DropPreviewBillboard, worldPos);
    }

    if (DownloadPillOverlay* pills = GetDownloadPillOverlay())
    {
        const Mathematics::Vector2 pillPoint = PillHostPoint(pointer);
        pills->ShowDragPill(slug, name.empty() ? slug : name, pillPoint.x, pillPoint.y);
    }
}

void SceneViewportDrop::SetAssetFilesDropPreview(UI::Interaction::DragDropManager& dragDrop,
                                                 SceneViewController& controller,
                                                 const std::vector<std::filesystem::path>& paths)
{
    if (paths.empty())
    {
        ClearDropPreviewModel();
        return;
    }

    const std::filesystem::path& first = paths[0];

    // Single-texture or single-material drag: highlight the mesh under the
    // cursor as the drop target.
    if (paths.size() == 1 && !first.empty())
    {
        const AssetType dragType = GetAssetTypeFromExtension(first.extension().string());
        if (dragType == AssetType::Texture || dragType == AssetType::Material)
        {
            ECS::World* world = m_Pane.GetWorld();
            if (!world)
            {
                ClearDropPreviewModel();
                return;
            }

            const ECS::EntityHandle hitEntity =
                Editor::PickSceneViewDropMesh(PointerRay(controller, DragPointerInPane(dragDrop)), *world,
                                              PreviewEntities())
                    .Entity;

            if (hitEntity != m_DropTargetHighlight)
            {
                controller.SetHoverEntity(hitEntity);
                m_DropTargetHighlight = hitEntity;
            }
            return;
        }
    }

    if (first.empty() || !Editor::IsPlacedModelFile(first))
    {
        ClearDropPreviewModel();
        return;
    }

    Engine::Renderer::RenderServices* renderServices = ResolveRenderServices();
    ECS::World* world = m_Pane.GetWorld();
    if (!renderServices || !world)
    {
        ClearDropPreviewModel();
        return;
    }

    auto& assets = *Services()->Context->Assets;
    const GUID assetGuid = assets.ResolveAssetGuid(first);
    if (assetGuid.IsNull())
    {
        ClearDropPreviewModel();
        return;
    }

    const Editor::SceneViewDropPoint dropPoint = Editor::ResolveSceneViewDropPoint(
        PointerRay(controller, DragPointerInPane(dragDrop)), *world, PreviewEntities());
    const Mathematics::WorldPosition worldPos = dropPoint.Position;

    if (!m_DropPreviewModel.has_value() || m_DropPreviewAssetGuid != assetGuid)
    {
        ClearDropPreviewModel();

        // A model not loaded yet is requested; the preview appears on a later
        // hover update once it has loaded, without waiting here.
        SharedPtr<Asset> asset = assets.GetAsset(assetGuid);
        if (!asset)
        {
            (void)assets.LoadAssetAsync(assetGuid, AssetLoadPriority::High);
            return;
        }
        auto* modelAsset = dynamic_cast<ModelAsset*>(asset.get());
        if (!modelAsset || !modelAsset->IsLoaded())
            return;

        const std::string name = std::string("(Preview) ") + first.stem().string();
        Engine::Renderer::ModelEntityResult created = Engine::Renderer::ModelEntityFactory::CreateFromModel(
            *renderServices, *world, *modelAsset, assetGuid, name, Editor::GetFbxModelEntityFactoryOptions(first));
        if (!created.IsValid())
            return;
        m_DropPreviewModel = std::move(created);
        m_DropPreviewAssetGuid = assetGuid;
    }

    if (m_DropPreviewModel.has_value() && m_DropPreviewModel->IsValid())
        Editor::PlaceDroppedRoot(*world, m_DropPreviewModel->rootEntity, worldPos);
}

} // namespace GameEngine
