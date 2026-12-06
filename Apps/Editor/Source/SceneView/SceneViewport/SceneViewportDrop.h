#pragma once

#include "AssetCore/GUID.h"
#include "ECS/Entity.h"
#include "Engine/Rendering/ModelEntityFactory.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/WorldPosition.h"
#include "SceneView/SceneViewport/SceneViewportEdits.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/Interaction/Types.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Engine::Renderer
{
class RenderServices;
}

namespace GameEngine::Mathematics
{
struct WorldRay;
}

namespace GameEngine::UI::Interaction
{
class DragDropManager;
}

namespace GameEngine::Editor
{
struct OnlineAssetDragPayload;
}

namespace GameEngine
{
class DownloadPillOverlay;
class SceneViewController;
class SceneViewport;
struct SceneViewportDropServices;

/// The asset drop of one Scene View pane: the preview while a drag is over the pane, and the drop along the pane's
/// own camera ray at the pointer. It edits through the pane's binding and its drop services. Main thread only.
class SceneViewportDrop final
{
public:
    explicit SceneViewportDrop(SceneViewport& pane);
    /// Removes the preview from the pane's world.
    ~SceneViewportDrop();
    SceneViewportDrop(const SceneViewportDrop&) = delete;
    SceneViewportDrop& operator=(const SceneViewportDrop&) = delete;

    /// True for the dragged assets the drop takes (asset files, asset bookmarks and online assets) while the pane's
    /// binding has drop services. Without them the drag passes to the pane's ancestors.
    bool AcceptsPayload(UI::Interaction::PayloadTypeId typeId) const;
    /// True when the window point (`x`, `y`) is inside the pane; `out` is the pane's empty space.
    bool HitTestDropTarget(float x, float y, UI::Interaction::DropHit& out) const;
    UI::Interaction::DropFeedback CanDrop(const UI::Interaction::DropRequest& request) const;
    void PerformDrop(const UI::Interaction::DropRequest& request);
    void SetDropPreview(const UI::Interaction::DropPreviewState& state);

    /// Replaces an online asset's preview anchor with the model once its early download has landed. The editor
    /// calls it once per frame for each live pane. Returns true when it moved files from the download cache into
    /// the project's assets.
    bool PollDragPreviewDownload();

private:
    void ClearDropPreviewModel();
    // The services of the pane's binding, or null while the pane has none.
    const SceneViewportDropServices* Services() const;
    Engine::Renderer::RenderServices* ResolveRenderServices() const;
    DownloadPillOverlay* GetDownloadPillOverlay() const;
    // `pointerInPane` in the pixels of the drag pill's host, the element that holds the panes.
    Mathematics::Vector2 PillHostPoint(const Mathematics::Vector2& pointerInPane) const;
    // The drag position in pixels from the pane's top-left corner.
    Mathematics::Vector2 DragPointerInPane(const UI::Interaction::DragDropManager& dragDrop) const;
    // The ray of `controller` through `pointerInPane` in the pane's view.
    Mathematics::WorldRay PointerRay(const SceneViewController& controller,
                                     const Mathematics::Vector2& pointerInPane) const;
    // The preview's entities, which the drop's picks skip so the preview does not hit itself.
    std::vector<ECS::EntityHandle> PreviewEntities() const;
    // The hierarchy selection and anchor before a drop, empty without the selection hook.
    SceneViewportEdits::DropSelection CaptureSelectionBefore() const;
    // Hands a finished drop on `world` to the drop-complete hook with the pane's edits.
    void CompleteSceneAssetDrop(ECS::World& world,
                                const std::vector<ECS::EntityHandle>& roots,
                                const SceneViewportEdits::DropSelection& before);
    void PerformOnlineAssetDrop(const Editor::OnlineAssetDragPayload& online);
    // Spawns a loaded model where a drop aimed: its entities, its exported materials, its place at the end of the
    // hierarchy. Returns the root, or an invalid handle (logged) when the model did not load.
    ECS::EntityHandle SpawnDroppedModel(ECS::World& world, Engine::Renderer::RenderServices& renderServices,
                                        const GUID& modelGuid, const std::filesystem::path& modelPath,
                                        const std::string& name, const Mathematics::WorldPosition& worldPos);
    // Spawns a dropped model once its load has landed and records the drop (CompleteDeferredDrop). Runs from
    // RunWhenAssetLoaded, which drops it when the pane is destroyed or a scene opened meanwhile cleared the world.
    void SpawnDeferredModelDrop(ECS::World* world, Engine::Renderer::RenderServices* renderServices,
                                const GUID& modelGuid, const std::filesystem::path& modelPath,
                                const std::string& name, const Mathematics::WorldPosition& worldPos,
                                const SceneViewportEdits::DropSelection& before);
    // Records a drop whose root appeared once its asset loaded, as an immediate drop is recorded: the structure
    // notice, the dirty mark, and the drop completion (the selection and one undo step).
    void CompleteDeferredDrop(ECS::World& world, ECS::EntityHandle root,
                              const SceneViewportEdits::DropSelection& before);
    // The preview of an online asset dragged over the pane: the model once it is in the project, else a hidden
    // anchor at the drop point with the download pill beside the pointer.
    void SetOnlineAssetDropPreview(UI::Interaction::DragDropManager& dragDrop, SceneViewController& controller,
                                   const Editor::OnlineAssetDragPayload& online);
    // The preview of an online asset bookmark dragged over the pane: a hidden anchor at the drop point with the
    // download pill beside the pointer.
    void SetOnlineBookmarkDropPreview(UI::Interaction::DragDropManager& dragDrop, SceneViewController& controller,
                                      const std::string& slug, const std::string& name);
    // The preview of asset files dragged over the pane: the outline of the mesh under the pointer for one texture
    // or material, the model at the drop point for a model.
    void SetAssetFilesDropPreview(UI::Interaction::DragDropManager& dragDrop, SceneViewController& controller,
                                  const std::vector<std::filesystem::path>& paths);

    SceneViewport& m_Pane;
    std::optional<Engine::Renderer::ModelEntityResult> m_DropPreviewModel;
    GUID m_DropPreviewAssetGuid{};
    ECS::EntityHandle m_DropPreviewBillboard{};
    std::string m_DropPreviewOnlineSlug;
    // The entity outlined as the target of a texture or material drag; cleared when the drag leaves the pane.
    ECS::EntityHandle m_DropTargetHighlight{};
};

} // namespace GameEngine
