#pragma once

// The editor's half of the placements of models whose Impostor switch is on (designs/rendering/far-representation.md,
// 3f, 3h, 3i): it asks for the far forms that the placement results admit and drops the others, gives each waiting
// bake its need (FarNeedSweep), logs each new refusal once, and gives the results the build's ranks.

#include "AssetCore/AssetReloadInvalidator.h"
#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"
#include "FarRepresentation/FarNeedSweep.h"
#include "FarRepresentation/FarRefusal.h"
#include "JobSystem/TaskHandle.h"
#include "Types/Types.h"

#include <atomic>
#include <cstddef>
#include <memory>

namespace GameEngine
{
class AssetManager;
namespace ECS
{
class World;
}
namespace Engine::Renderer
{
class FarPlacementResults;
class RenderServices;
} // namespace Engine::Renderer

namespace Editor
{

class FarRepresentationBakeService;
struct FarBuildSceneRead;

class FarPlacementTracker
{
  public:
    FarPlacementTracker(FarRepresentationBakeService& bake, Engine::Renderer::RenderServices& services,
                        AssetManager& assets);
    ~FarPlacementTracker();
    FarPlacementTracker(const FarPlacementTracker&) = delete;
    FarPlacementTracker& operator=(const FarPlacementTracker&) = delete;

    /// On the schedule's thread, after `results` updated: asks, drops and logs when the results formed again, and gives
    /// the waiting bakes their need (FarNeedSweep). While a model is over the bound, it counts one read scene of the
    /// build per call and gives `results` the ranks once the count is complete.
    void Update(const ECS::World& world, Engine::Renderer::FarPlacementResults& results);

    /// Forgets the build's count at a scene or project swap: the next Update drops the ranks it gave, and the
    /// bound ranks by identity until the count is read again. A running scene read is cancelled.
    void Forget();

  private:
    // Tests wait for the scene-read job in flight (FarRepresentationEditorTests.cpp).
    friend struct FarPlacementTrackerTestAccess;

    // A refusal that the Log reported, so a placement that keeps it is not reported again.
    struct LoggedRefusal
    {
        ECS::EntityHandle Root;
        GUID Model;
        FarRefusal Refusal;
    };

    void AskForAdmitted(const Engine::Renderer::FarPlacementResults& results);
    // One Log line for each model and refusal that placements entered since the last formed results, with the count
    // of those placements.
    void LogNewRefusals(const ECS::World& world, const Engine::Renderer::FarPlacementResults& results);
    void UpdateBuildRanks(Engine::Renderer::FarPlacementResults& results);
    // Cancels the scene read in flight and keeps its job until it ends.
    void DropSceneRead();
    void StartSceneRead();
    // Collects the reading job and counts one read scene; true when the count became complete.
    bool AdvanceBuildCount();

    FarRepresentationBakeService& m_Bake;
    Engine::Renderer::RenderServices& m_Services;
    AssetManager& m_Assets;
    uint64 m_SeenVersion = 0;
    // Sorted by root.
    Vector<LoggedRefusal> m_Logged;
    // Set on the watcher thread when a scene file changes: the build's count is read again.
    std::shared_ptr<std::atomic<bool>> m_ScenesChanged;
    AssetReloadInvalidator m_SceneEvents;
    // The build's count: a job reads the scene files; Update counts one read scene at a time.
    std::shared_ptr<FarBuildSceneRead> m_SceneRead;
    JobSystem::TaskHandle m_SceneReadTask;
    // Reads cancelled before they ended; each is waited for before the tracker goes.
    Vector<JobSystem::TaskHandle> m_DroppedReads;
    std::size_t m_NextSceneToCount = 0;
    bool m_HasBuildCounts = false;
    // The ranks given to the results must be dropped at the next Update.
    bool m_DropRanks = false;
    Vector<Engine::Renderer::FarCombinationCount> m_CountingCounts;
    FarNeedSweep m_Needs;
};

} // namespace Editor
} // namespace GameEngine
