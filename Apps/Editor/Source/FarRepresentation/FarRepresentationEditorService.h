#pragma once

// The editor's far representation: the bake service with its far form index, the placement tracker and the bake
// before a build, driven once per frame from the render graph tick of one window, after the primary world's
// placement results update.

#include "Editor/RenderGraphTickRegistry.h"
#include "Editor/Registries/EditorService.h"
#include "Engine/Build/FarFormExport.h"
#include "Types/Types.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace GameEngine
{
class AssetManager;
class UIManager;
namespace Engine::Renderer
{
class FarPlacementResults;
class RenderServices;
} // namespace Engine::Renderer

namespace Editor
{

struct EditorServiceContext;
class FarBuildBake;
struct FarBuildRunningJobs;
class FarPlacementTracker;
class FarRepresentationBakeService;

class FarRepresentationEditorService final : public IEditorService
{
  public:
    /// The editor service factory (EditorServiceRegistry): null with no renderer or no tick registry.
    static std::unique_ptr<IEditorService> Create(const EditorServiceContext& context);

    /// The service of this editor process; null before the editor's services start and after they stop.
    static FarRepresentationEditorService* Find();

    FarRepresentationEditorService(Engine::Renderer::RenderServices& services, RenderGraphTickRegistry& ticks,
                                   AssetManager& assets);
    ~FarRepresentationEditorService() override;
    FarRepresentationEditorService(const FarRepresentationEditorService&) = delete;
    FarRepresentationEditorService& operator=(const FarRepresentationEditorService&) = delete;

    void ReleaseSceneScoped(ECS::World& world) override;

    FarRepresentationBakeService& Bake() { return *m_Bake; }
    const FarRepresentationBakeService& Bake() const { return *m_Bake; }
    /// The placement results of the primary world, to read; null before the world's schedule first updates them.
    const Engine::Renderer::FarPlacementResults* Results() const;

    /// Bakes the far forms of a build of `scenes`, the built platform's scene list, before the build starts
    /// (FarBuildBake). On the frame thread, the tick calls `progress` when the status line changes and
    /// `done` once with the far forms, each baked or failed. Replaces a preparation in flight, whose `done` never runs.
    void PrepareBuild(Vector<std::string> scenes, std::function<void(const std::string&)> progress,
                      std::function<void(Vector<FarFormBuildInput>)> done);

    /// Stops the preparation in flight; its `done` never runs. Waits for no job: the service keeps the preparation's
    /// running jobs until they end.
    void CancelBuildPreparation();

  private:
    // The render graph tick: in the window it follows, asks for the far forms that the results admit and drives the
    // bake; in every window, binds the previews to that window's `ui`.
    void Tick(uint64_t windowId, UIManager* ui, Rendering::RenderGraph::RGFrame& frame);
    // True when `windowId` is the window the service follows: the first that ticks, then another window
    // that ticks twice in a row, because then the followed window does not tick.
    bool FollowTickingWindow(uint64_t windowId);
    // The tick registry's release: takes the bake service's files from the far form feature, drops the baker's
    // renderer resources and forgets the tick.
    void Release();
    // The current file of a baked far form, for the far form feature.
    std::optional<std::filesystem::path> CurrentFile(const GUID& model, const FarCombination& combination) const;
    // Advances the build's preparation, reports its progress, and hands its far forms to `done` once it ends.
    void UpdateBuildPreparation();

    RenderGraphTickRegistry& m_Ticks;
    Engine::Renderer::RenderServices& m_Services;
    std::weak_ptr<std::atomic<bool>> m_ServicesAlive;
    AssetManager& m_Assets;
    std::unique_ptr<FarRepresentationBakeService> m_Bake;
    std::unique_ptr<FarPlacementTracker> m_Placements;
    std::unique_ptr<FarBuildBake> m_BuildPreparation;
    // The jobs of cancelled preparations, until each is done; the destructor waits for the rest.
    Vector<FarBuildRunningJobs> m_CancelledBuildJobs;
    std::function<void(const std::string&)> m_BuildProgress;
    std::function<void(Vector<FarFormBuildInput>)> m_BuildDone;
    std::string m_LastBuildProgress;
    RenderGraphTickRegistry::Handle m_Tick = RenderGraphTickRegistry::kInvalidHandle;
    uint64_t m_WindowId = 0;
    uint64_t m_LastWindowId = 0;
    // The bake service's version whose files the far form feature located.
    uint64_t m_LocatedVersion = 0;
};

} // namespace Editor
} // namespace GameEngine
