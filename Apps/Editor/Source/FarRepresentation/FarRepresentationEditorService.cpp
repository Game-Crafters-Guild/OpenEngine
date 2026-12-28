#include "FarRepresentation/FarRepresentationEditorService.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "Editor/Registries/EditorServiceRegistry.h"
#include "Engine/Rendering/FarRepresentation/FarFormRenderFeature.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/RenderServices.h"
#include "FarRepresentation/FarBuild/FarBuildBake.h"
#include "FarRepresentation/FarPlacementTracker.h"
#include "FarRepresentation/FarRepresentationBakeService.h"

#include <cassert>

namespace GameEngine::Editor
{

namespace
{
FarRepresentationEditorService* s_Instance = nullptr;

// The placement results of the primary world. Of the editor's code, only the service's tick writes them, through
// the tracker's build ranks.
Engine::Renderer::FarPlacementResults* PrimaryWorldResults()
{
    const ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    const auto* state = world ? world->GetSingleton<Engine::Renderer::FarPlacementResultsState>() : nullptr;
    return state ? state->Results : nullptr;
}
} // namespace

std::unique_ptr<IEditorService> FarRepresentationEditorService::Create(const EditorServiceContext& context)
{
    if (!context.Render || !context.Ticks)
        return nullptr;
    return std::make_unique<FarRepresentationEditorService>(*context.Render, *context.Ticks,
                                                            EngineCore::GetInstance().GetAssetManager());
}

FarRepresentationEditorService* FarRepresentationEditorService::Find()
{
    return s_Instance;
}

FarRepresentationEditorService::FarRepresentationEditorService(Engine::Renderer::RenderServices& services,
                                                               RenderGraphTickRegistry& ticks, AssetManager& assets)
    : m_Ticks(ticks), m_Services(services), m_ServicesAlive(services.LifetimeToken()), m_Assets(assets),
      m_Bake(std::make_unique<FarRepresentationBakeService>(services, assets)),
      m_Placements(std::make_unique<FarPlacementTracker>(*m_Bake, services, assets))
{
    assert(!s_Instance && "one far representation service per editor process");
    s_Instance = this;
    m_Tick = m_Ticks.Register([this](uint64_t windowId, UIManager* ui, Rendering::RenderGraph::RGFrame& frame)
                              { Tick(windowId, ui, frame); },
                              [this] { Release(); });
    m_Services.EnsureFeature<Engine::Renderer::FarFormRenderFeature>(assets.GetRegistry(), assets.GetJobSystem())
        .SetFileLocator([this](const GUID& model, const FarCombination& combination)
                        { return CurrentFile(model, combination); });
}

std::optional<std::filesystem::path> FarRepresentationEditorService::CurrentFile(const GUID& model,
                                                                                 const FarCombination& combination) const
{
    FarFormSummary summary = m_Bake->Summary(model, combination);
    if (summary.State != Engine::Renderer::FarBakeState::Baked)
        return std::nullopt;
    return std::move(summary.File);
}

FarRepresentationEditorService::~FarRepresentationEditorService()
{
    // Release marks the tick gone when the tick registry runs teardown first; check RenderServices'
    // lifetime token so unwinding after RenderServices ends never touches a destroyed feature map.
    if (m_Tick != RenderGraphTickRegistry::kInvalidHandle)
    {
        m_Ticks.Unregister(m_Tick);
        if (Engine::Renderer::RenderServices::IsAlive(m_ServicesAlive))
            if (auto* farForms = m_Services.GetFeature<Engine::Renderer::FarFormRenderFeature>())
                farForms->SetFileLocator({});
    }
    m_BuildPreparation.reset();
    // A cancelled bake's read job reads the asset manager, which outlives the service but not the engine.
    for (FarBuildRunningJobs& jobs : m_CancelledBuildJobs)
        for (JobSystem::TaskHandle& task : jobs.Tasks)
            task.Wait();
    m_Placements.reset();
    m_Bake.reset();
    s_Instance = nullptr;
}

void FarRepresentationEditorService::ReleaseSceneScoped(ECS::World&)
{
    m_Placements->Forget();
}

const Engine::Renderer::FarPlacementResults* FarRepresentationEditorService::Results() const
{
    return PrimaryWorldResults();
}

void FarRepresentationEditorService::Tick(uint64_t windowId, UIManager* ui, Rendering::RenderGraph::RGFrame& frame)
{
    if (FollowTickingWindow(windowId))
    {
        const ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
        if (Engine::Renderer::FarPlacementResults* results = PrimaryWorldResults(); world && results)
            m_Placements->Update(*world, *results);
        UpdateBuildPreparation();
        m_Bake->DeclareFrame(frame);
        if (m_Bake->GetVersion() != m_LocatedVersion)
        {
            if (auto* farForms = m_Services.GetFeature<Engine::Renderer::FarFormRenderFeature>())
                farForms->FilesChanged();
            m_LocatedVersion = m_Bake->GetVersion();
        }
    }
    // Every window's inspector can show a preview, so each window's UI binds them.
    if (ui)
        m_Bake->BindPreviews(windowId, *ui);
}

bool FarRepresentationEditorService::FollowTickingWindow(uint64_t windowId)
{
    // Two ticks in a row from one other window mean that the followed window does not tick: it closed.
    const bool otherTicksAgain = windowId != m_WindowId && windowId == m_LastWindowId;
    if (m_WindowId == 0 || otherTicksAgain)
        m_WindowId = windowId;
    m_LastWindowId = windowId;
    return windowId == m_WindowId;
}

void FarRepresentationEditorService::PrepareBuild(Vector<std::string> scenes,
                                                  std::function<void(const std::string&)> progress,
                                                  std::function<void(Vector<FarFormBuildInput>)> done)
{
    CancelBuildPreparation();
    // The source and the rule folder that BuildPipeline::Execute hands AssetCollector::CollectGameContent.
    m_BuildPreparation =
        std::make_unique<FarBuildBake>(*m_Bake, m_Services, m_Assets, std::move(scenes),
                                       std::string(kAssetSourceAliasProject),
                                       EngineCore::GetInstance().GetResolvedAssetRoot());
    m_BuildProgress = std::move(progress);
    m_BuildDone = std::move(done);
    m_LastBuildProgress.clear();
}

void FarRepresentationEditorService::CancelBuildPreparation()
{
    if (m_BuildPreparation)
    {
        FarBuildRunningJobs jobs = m_BuildPreparation->Cancel();
        if (!jobs.Tasks.empty())
            m_CancelledBuildJobs.push_back(std::move(jobs));
    }
    m_BuildPreparation.reset();
    m_BuildProgress = nullptr;
    m_BuildDone = nullptr;
}

void FarRepresentationEditorService::UpdateBuildPreparation()
{
    std::erase_if(m_CancelledBuildJobs, [](const FarBuildRunningJobs& jobs) { return jobs.IsDone(); });
    if (!m_BuildPreparation)
        return;
    m_BuildPreparation->Update();
    if (std::string progress = m_BuildPreparation->Progress(); progress != m_LastBuildProgress)
    {
        m_LastBuildProgress = std::move(progress);
        if (m_BuildProgress)
            m_BuildProgress(m_LastBuildProgress);
    }
    if (!m_BuildPreparation->IsDone())
        return;
    Vector<FarFormBuildInput> farForms = m_BuildPreparation->FarForms();
    std::function<void(Vector<FarFormBuildInput>)> done = std::move(m_BuildDone);
    CancelBuildPreparation();
    if (done)
        done(std::move(farForms));
}

void FarRepresentationEditorService::Release()
{
    if (Engine::Renderer::RenderServices::IsAlive(m_ServicesAlive))
        if (auto* farForms = m_Services.GetFeature<Engine::Renderer::FarFormRenderFeature>())
            farForms->SetFileLocator({});
    m_Bake->ReleaseRenderer();
    m_Tick = RenderGraphTickRegistry::kInvalidHandle;
}

} // namespace GameEngine::Editor
