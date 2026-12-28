#include "FarRepresentation/FarBuild/FarBuildBake.h"

#include "Assets/AssetRegistry.h"
#include "Components/PrefabInstance.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/MeshLODThresholds.h"
#include "Engine/Rendering/RenderServices.h"
#include "FarRepresentation/FarBuild/FarBuildSceneRead.h"
#include "FarRepresentation/FarRepresentationBakeService.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Rendering/Core/LodProjection.h"
#include "SplineECS/SplineService.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <future>
#include <limits>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

using Engine::Renderer::FarBakeState;

// How long a far form may take from its request, a wait on loading materials or textures included, before it fails.
constexpr std::chrono::seconds kBakeWait{300};

// The reach of a placement that code can spawn anywhere (an Always prefab): a camera can stand at any distance from it.
constexpr float kReachUnbounded = std::numeric_limits<float>::max();

// The cause of a far form whose drawn parts have no triangle at their last level, so its switch size measures 0.
constexpr const char* kNoSwitchFailure =
    "its parts draw no triangle at their last mesh level, so it has no switch size. Give the last mesh level of those "
    "parts triangles";

// One warning for the prefab instances and the subscenes of the scene `path` that have no objects to count.
void WarnOfLostFiles(const std::filesystem::path& path, const Scene::SceneDegradation& degradation)
{
    const auto isLost = [](const Scene::SceneDegradation::Skip& skip)
    { return skip.kind == Scene::SceneDegradation::SkipKind::LostFile; };
    const auto first = std::ranges::find_if(degradation.skips, isLost);
    if (first == degradation.skips.end())
        return;
    Logger::Log::Warning("Impostors: '{}' has {} prefab instances or subscenes that did not load; their placements are "
                         "not counted. Repair the files, then build again. The first is '{}': {}",
                         PathToUtf8(path), std::ranges::count_if(degradation.skips, isLost), first->entityId,
                         first->message);
}

bool IsReady(AssetFuture& future)
{
    return future.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
}

// Whether a camera `reach` model units from a placement's root sees the keyed far form `summary` below its switch size
// in the LOD reference view (kLodRefVerticalFovDegrees over kLodSseFallbackViewportH rows). It takes the sphere's far
// side: its center is up to its length from the root.
bool CanGetFar(float reach, const FarFormSummary& summary)
{
    if (reach >= kReachUnbounded)
        return true;
    const Rendering::LodProjection reference{.ScaleY = Rendering::LodRefProjScaleY()};
    const float diameterPx = reference.Coverage(summary.SphereRadius, reach + summary.SphereCenter.Length()) *
                             static_cast<float>(Rendering::kLodSseFallbackViewportH);
    return diameterPx < summary.Switch.SizePx;
}

// Adds `counted` to `counts`: the placements of one combination add up, and its reach is the largest.
void MergeCounts(Vector<Engine::Renderer::FarCombinationCount>& counts,
                 const Vector<Engine::Renderer::FarCombinationCount>& counted)
{
    for (const Engine::Renderer::FarCombinationCount& count : counted)
    {
        const auto same = std::find_if(counts.begin(), counts.end(),
                                       [&count](const Engine::Renderer::FarCombinationCount& kept)
                                       { return kept.Model == count.Model && kept.Combination == count.Combination; });
        if (same == counts.end())
        {
            counts.push_back(count);
            continue;
        }
        same->Placements += count.Placements;
        same->Reach = std::max(same->Reach, count.Reach);
    }
}

} // namespace

FarBuildBake::FarBuildBake(FarRepresentationBakeService& bake, Engine::Renderer::RenderServices& services,
                           AssetManager& assets, Vector<std::string> scenes, std::string shipSource,
                           std::filesystem::path shipRuleRoot)
    : m_Bake(bake), m_Services(services), m_Assets(assets),
      m_Read(StartFarBuildSceneRead(assets, std::move(shipSource), std::move(shipRuleRoot)))
{
    m_ReadTask = EngineCore::GetInstance().GetJobSystem().Submit(
        [read = m_Read, scenes = std::move(scenes)]
        {
            ReadFarBuildScenes(*read, scenes);
            ReadFarAlwaysPrefabs(*read);
        });
}

FarBuildBake::~FarBuildBake()
{
    m_Read->Cancelled.store(true, std::memory_order_relaxed);
    if (m_ReadTask.IsValid())
        m_ReadTask.Wait();
    for (AssetLoad& load : m_Loads)
        if (load.Parse.IsValid())
            load.Parse.Wait();
    m_Bake.ReleaseBuild();
}

bool FarBuildRunningJobs::IsDone() const
{
    return std::all_of(Tasks.begin(), Tasks.end(), [](const JobSystem::TaskHandle& task) { return task.IsDone(); });
}

FarBuildRunningJobs FarBuildBake::Cancel()
{
    m_Read->Cancelled.store(true, std::memory_order_relaxed);
    FarBuildRunningJobs running;
    running.Read = m_Read;
    if (m_ReadTask.IsValid())
        running.Tasks.push_back(std::exchange(m_ReadTask, {}));
    for (AssetLoad& load : m_Loads)
        if (load.Parse.IsValid())
            running.Tasks.push_back(std::exchange(load.Parse, {}));
    return running;
}

void FarBuildBake::Update()
{
    GE_CPU_PROFILE_SCOPE("FarBuildBake.Update");
    switch (m_Stage)
    {
    case Stage::Reading:
        if (!m_ReadTask.IsDone())
            return;
        StartModelLoads();
        m_Stage = Stage::LoadingModels;
        return;
    case Stage::LoadingModels:
        if (AdvanceLoads())
            m_Stage = Stage::Counting;
        return;
    case Stage::Counting:
        if (m_NextScene < m_CountedDocuments.size())
        {
            CountScene(*m_CountedDocuments[m_NextScene++]);
            return;
        }
        AdmitFarForms();
        StartMaterialLoads();
        m_Stage = Stage::LoadingMaterials;
        return;
    case Stage::LoadingMaterials:
        if (AdvanceLoads())
            m_Stage = m_Settled == m_FarForms.size() ? Stage::Done : Stage::Baking;
        return;
    case Stage::Baking:
        for (std::size_t index = 0; index < m_FarForms.size(); ++index)
            if (!m_Pending[index].Settled && AdvanceBake(index))
            {
                m_Pending[index].Settled = true;
                ++m_Settled;
            }
        if (m_Settled == m_FarForms.size())
            m_Stage = Stage::Done;
        return;
    case Stage::Done: return;
    }
}

void FarBuildBake::StartModelLoads()
{
    Vector<GUID> models;
    Vector<GUID> placedPrefabs;
    for (const Scene::SceneDocument& document : m_Read->Documents)
        ReadPlacements(document, models, placedPrefabs);
    for (const FarBuildSceneRead::AlwaysPrefab& prefab : m_Read->AlwaysPrefabs)
        ReadPlacements(prefab.Document, models, placedPrefabs);
    // An Always prefab that any read document places counts inside it, whatever the order of the prefabs.
    for (const FarBuildSceneRead::AlwaysPrefab& prefab : m_Read->AlwaysPrefabs)
        if (std::find(placedPrefabs.begin(), placedPrefabs.end(), prefab.Prefab) != placedPrefabs.end())
            std::erase(m_CountedDocuments, &prefab.Document);
    for (const GUID& model : models)
        m_Loads.push_back(AssetLoad{model, m_Assets.LoadAssetAsync(model), true});
}

void FarBuildBake::ReadPlacements(const Scene::SceneDocument& document, Vector<GUID>& models,
                                  Vector<GUID>& placedPrefabs)
{
    ECS::World world;
    SplineECS::SplineService::RegisterWorldHooks(world);
    const Scene::SceneInstantiateResult placed = Scene::InstantiateSceneDocument(world, document);
    if (!placed)
        return;
    WarnOfLostFiles(document.Path, placed.Degradation);
    for (const GUID& model : Engine::Renderer::FarPlacedModels(world))
        if (std::find(models.begin(), models.end(), model) == models.end() &&
            Engine::Renderer::IsImpostorOn(m_Assets.GetRegistry(), model))
            models.push_back(model);
    // A prefab document holds no instance of itself: its file has no marker on its root, and a section that names
    // its own file fails the load as a cycle.
    world.Query<ECS::Read<Components::PrefabInstance>>().Each(
        [&placedPrefabs](const Components::PrefabInstance& instance) { placedPrefabs.push_back(instance.Source); });
    m_CountedDocuments.push_back(&document);
}

void FarBuildBake::StartMaterialLoads()
{
    Vector<GUID> materials;
    for (const FarFormBuildInput& farForm : m_FarForms)
        for (const GUID& material : farForm.Combination.Materials)
        {
            AssetMetadata metadata{};
            if (!material.IsNull() && !m_Services.Materials().Registry().Find(material) &&
                m_Assets.GetRegistry().TryGetAssetMetadata(material, metadata) &&
                std::find(materials.begin(), materials.end(), material) == materials.end())
                materials.push_back(material);
        }
    for (const GUID& material : materials)
        m_Loads.push_back(AssetLoad{material, m_Assets.LoadAssetAsync(material), false});
}

bool FarBuildBake::AdvanceLoads()
{
    bool ended = true;
    for (AssetLoad& load : m_Loads)
    {
        AdvanceLoad(load);
        ended = ended && load.Now == AssetLoad::Step::Ended;
    }
    return ended;
}

void FarBuildBake::AdvanceLoad(AssetLoad& load)
{
    if (load.Now == AssetLoad::Step::Loading)
    {
        if (!IsReady(load.Future))
            return;
        load.Loaded = load.Future.get();
        if (!load.Loaded)
        {
            load.Failed = true;
            load.Now = AssetLoad::Step::Ended;
            return;
        }
        load.Parse = load.IsModel ? Engine::Renderer::ParseModelSurfacesOffThread(m_Services, *load.Loaded)
                                  : Engine::Renderer::ParseMaterialSurfacesOffThread(m_Services, *load.Loaded);
        load.Now = AssetLoad::Step::Parsing;
    }
    if (load.Now != AssetLoad::Step::Parsing || (load.Parse.IsValid() && !load.Parse.IsDone()))
        return;
    // A model-derived material is not a standalone one: its model registers it.
    if (load.IsModel)
        load.Failed =
            !Engine::Renderer::RegisterLoadedModelRenderResources(m_Services, load.Guid, *load.Loaded).has_value();
    else
        Engine::Renderer::RegisterLoadedStandaloneMaterial(m_Services, load.Guid, load.Loaded.get());
    load.Now = AssetLoad::Step::Ended;
}

void FarBuildBake::CountScene(const Scene::SceneDocument& document)
{
    Vector<Engine::Renderer::FarCombinationCount> counted;
    Engine::Renderer::CountFarCombinations(document, m_Services.GetMeshGPURegistry(), m_Assets, counted);
    // Code spawns an Always prefab anywhere: its own document does not bound where a camera stands.
    const bool alwaysPrefab = std::any_of(m_Read->AlwaysPrefabs.begin(), m_Read->AlwaysPrefabs.end(),
                                          [&document](const FarBuildSceneRead::AlwaysPrefab& prefab)
                                          { return &prefab.Document == &document; });
    if (alwaysPrefab)
        for (Engine::Renderer::FarCombinationCount& count : counted)
            count.Reach = kReachUnbounded;
    MergeCounts(m_Counts, counted);
}

void FarBuildBake::AdmitFarForms()
{
    std::erase_if(m_Counts, [this](const Engine::Renderer::FarCombinationCount& count)
                  { return !Engine::Renderer::IsImpostorOn(m_Assets.GetRegistry(), count.Model); });
    for (const Engine::Renderer::FarCombinationCount& count : Engine::Renderer::AdmitBuiltFarCombinations(m_Counts))
    {
        FarFormBuildInput farForm;
        farForm.Model = count.Model;
        farForm.Combination = count.Combination;
        farForm.Placements = count.Placements;
        farForm.Name = DescribeFarForm(m_Assets.GetRegistry(), count.Model, count.Combination);
        m_FarForms.push_back(std::move(farForm));
        m_Pending.push_back(Pending{.Reach = count.Reach});
    }
    // A placed model with its switch on that does not load fails the build, as a far form that fails to bake does.
    for (const AssetLoad& load : m_Loads)
    {
        if (!load.Failed)
            continue;
        FarFormBuildInput farForm;
        farForm.Model = load.Guid;
        farForm.Name = DescribeFarForm(m_Assets.GetRegistry(), load.Guid, {});
        farForm.Failure = "the model does not load. Fix its source file";
        m_FarForms.push_back(std::move(farForm));
        m_Pending.push_back(Pending{.Settled = true});
        ++m_Settled;
    }
    m_Loads.clear();
}

bool FarBuildBake::AdvanceBake(std::size_t index)
{
    FarFormBuildInput& farForm = m_FarForms[index];
    Pending& pending = m_Pending[index];
    if (!pending.Asked)
    {
        m_Bake.AskForBuild(farForm.Model, farForm.Combination);
        pending.Asked = true;
        pending.BakeEndsBy = Clock::now() + kBakeWait;
        return false;
    }
    const FarFormSummary summary = m_Bake.Summary(farForm.Model, farForm.Combination);
    if (summary.State == FarBakeState::Failed)
    {
        farForm.Failure = summary.Failure;
        return true;
    }
    if (!pending.Sent && summary.State == FarBakeState::WaitingToBeSeenFar && summary.Switch.SizePx <= 0.0f)
    {
        farForm.Failure = kNoSwitchFailure;
        return true;
    }
    // The switch size is known once the request is keyed. The test reads the key, not the cache, so a build packs the
    // same far forms whatever the editor baked before.
    if (!pending.Sent && summary.Switch.SizePx > 0.0f)
    {
        if (!CanGetFar(pending.Reach, summary))
        {
            farForm.NotFar = true;
            return true;
        }
        m_Bake.BakeNow(ComputeFarIdentityHash(farForm.Model, farForm.Combination));
        pending.Sent = true;
    }
    if (pending.Sent && summary.State == FarBakeState::Baked)
    {
        farForm.File = summary.File;
        return true;
    }
    if (Clock::now() >= pending.BakeEndsBy)
    {
        farForm.Failure = std::format("the bake did not end in {} s", kBakeWait.count());
        return true;
    }
    return false;
}

std::string FarBuildBake::Progress() const
{
    switch (m_Stage)
    {
    case Stage::Reading:
    case Stage::LoadingModels:
    case Stage::Counting:
    case Stage::LoadingMaterials: return "Finding the impostors of the built scenes...";
    case Stage::Baking:
        return std::format("Baking impostors for the build: {} of {}...", m_Settled, m_FarForms.size());
    case Stage::Done: return "Impostors are ready.";
    }
    return {};
}

} // namespace GameEngine::Editor
