#include "FarRepresentation/FarPlacementTracker.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "ECS/World.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Editor/Settings/BuildSettingsStore.h"
#include "Engine/Build/BuildPlatforms.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/RenderServices.h"
#include "FarRepresentation/FarBuild/FarBuildSceneRead.h"
#include "FarRepresentation/FarRepresentationBakeService.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <optional>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

using Engine::Renderer::FarCombinationCount;
using Engine::Renderer::FarCombinationRank;
using Engine::Renderer::FarPlacementResult;
using Engine::Renderer::FarPlacementResults;

// The scenes a build ships, for any platform, each once: the list each platform's build reads, which is the
// project's startup scene when no list names a scene. None while no project is open.
Vector<std::string> ShippedScenes(const std::filesystem::path& projectRoot, bool isStagingRoot)
{
    Vector<std::string> scenes;
    for (const BuildPlatformInfo& platform : GetBuildPlatforms())
        for (std::string& scene : LoadEffectiveBuildScenes(std::string(platform.Name), projectRoot, isStagingRoot))
            if (std::find(scenes.begin(), scenes.end(), scene) == scenes.end())
                scenes.push_back(std::move(scene));
    return scenes;
}

// Runs as a job: reads the build's scene lists, then each scene and the prefabs it names, with no world.
void ReadBuildScenes(FarBuildSceneRead& read)
{
    ReadFarBuildScenes(read, ShippedScenes(read.ProjectRoot, read.ProjectRootIsStaging));
}

// The build's count as the bound ranks it: each combination by its identity.
Vector<FarCombinationRank> RanksOf(const Vector<FarCombinationCount>& counts)
{
    Vector<FarCombinationRank> ranks;
    ranks.reserve(counts.size());
    for (const FarCombinationCount& count : counts)
        ranks.push_back({ComputeFarIdentityHash(count.Model, count.Combination), count.Placements});
    return ranks;
}

std::string ModelFileName(const AssetManager& assets, const GUID& model)
{
    AssetMetadata metadata{};
    if (assets.GetRegistry().TryGetAssetMetadata(model, metadata) && !metadata.Path.empty())
        return metadata.Path.OnDisk().filename().string();
    return model.ToString();
}

// The placements of one model that entered one refusal in an update, and the first of them in root order.
struct NewRefusals
{
    FarRefusal Refusal;
    ECS::EntityHandle First;
    const FarPlacementResult* FirstResult = nullptr;
    uint32 Count = 0;
};

void AddNewRefusal(Vector<NewRefusals>& groups, ECS::EntityHandle root, const FarPlacementResult& result,
                   const FarRefusal& refusal)
{
    for (NewRefusals& group : groups)
        if (group.FirstResult->Model == result.Model && group.Refusal == refusal)
        {
            ++group.Count;
            return;
        }
    groups.push_back({refusal, root, &result, 1u});
}

// One Log line for a group: the count, the model, the reason, and the first placement with the parts it names.
std::string NewRefusalsLine(const ECS::World& world, const AssetManager& assets, const NewRefusals& group)
{
    const FarPlacementResult& first = *group.FirstResult;
    const std::string model = ModelFileName(assets, first.Model);
    const std::string reason = FarRefusalReason(first.Model, group.Refusal);
    Vector<std::string> sentences;
    if (group.Count == 1u)
        sentences.push_back(std::format("Impostor: the placement {} of {} cannot make an impostor: {}",
                                        EntityDisplayName(world, group.First), model, reason));
    else
    {
        sentences.push_back(std::format("Impostor: {} of {} cannot make an impostor: {}",
                                        FormatCount(group.Count, "placement", "placements"), model, reason));
        sentences.push_back(std::format("The first is {}.", EntityDisplayName(world, group.First)));
    }
    Vector<std::string> parts;
    for (ECS::EntityHandle part : first.ReasonParts)
        parts.push_back(EntityDisplayName(world, part));
    if (!parts.empty())
        sentences.push_back(std::format("Its parts that draw {}: {}.", FarSubmeshName(first.Model, group.Refusal.Submesh),
                                        Join(parts, ", ", " and ")));
    return Join(sentences, " ");
}

} // namespace

FarPlacementTracker::FarPlacementTracker(FarRepresentationBakeService& bake, Engine::Renderer::RenderServices& services,
                                         AssetManager& assets)
    : m_Bake(bake), m_Services(services), m_Assets(assets),
      m_ScenesChanged(std::make_shared<std::atomic<bool>>(false)),
      m_SceneEvents(assets.GetEventDispatcher(), AssetType::Scene,
                    [flag = m_ScenesChanged](const GUID&) { flag->store(true, std::memory_order_relaxed); },
                    AssetReloadInvalidator::EventSet::ContentEvents)
{
}

FarPlacementTracker::~FarPlacementTracker()
{
    // A scene read reads the asset manager, which outlives the tracker but not the engine.
    DropSceneRead();
    for (JobSystem::TaskHandle& task : m_DroppedReads)
        task.Wait();
}

void FarPlacementTracker::Update(const ECS::World& world, FarPlacementResults& results)
{
    GE_CPU_PROFILE_SCOPE("FarPlacementTracker.Update");
    std::erase_if(m_DroppedReads, [](const JobSystem::TaskHandle& task) { return task.IsDone(); });
    UpdateBuildRanks(results);
    if (results.GetVersion() != m_SeenVersion)
    {
        m_SeenVersion = results.GetVersion();
        AskForAdmitted(results);
        LogNewRefusals(world, results);
    }
    m_Needs.Update(world, results, m_Services.Views(), m_Bake, FarNeedSweep::Clock::now());
}

void FarPlacementTracker::Forget()
{
    DropSceneRead();
    m_HasBuildCounts = false;
    m_DropRanks = true;
    m_Logged.clear();
}

void FarPlacementTracker::AskForAdmitted(const FarPlacementResults& results)
{
    // Each admitted far form is asked for once, at the first placement that the update counted for it. A model holds
    // at most kMaxFarFormsPerModel far forms, so the pass is linear in the placements.
    Vector<uint64> admitted;
    for (const auto& [root, result] : results.All())
    {
        if (!result.Admitted)
            continue;
        const Engine::Renderer::FarModelPlacements* model = results.PlacementsOf(result.Model);
        if (!model)
            continue;
        const uint64 identity = result.Identity;
        const auto farForm = std::find_if(model->PlacementsPerFarForm.begin(), model->PlacementsPerFarForm.end(),
                                          [identity](const Engine::Renderer::FarFormPlacements& candidate)
                                          { return candidate.Identity == identity; });
        if (farForm == model->PlacementsPerFarForm.end() || farForm->First != root)
            continue;
        m_Bake.Ask(result.Model, result.Placement.Combination);
        admitted.push_back(result.Identity);
    }
    m_Bake.KeepOnly(admitted);
}

void FarPlacementTracker::LogNewRefusals(const ECS::World& world, const FarPlacementResults& results)
{
    Vector<NewRefusals> groups;
    Vector<LoggedRefusal> logged;
    for (const auto& [root, result] : results.All())
    {
        const std::optional<FarRefusal> refusal = RefusalOf(result);
        if (!refusal)
            continue;
        logged.push_back({root, result.Model, *refusal});
        const auto before = std::lower_bound(m_Logged.begin(), m_Logged.end(), root,
                                             [](const LoggedRefusal& entry, ECS::EntityHandle key) { return entry.Root < key; });
        if (before != m_Logged.end() && before->Root == root && before->Model == result.Model && before->Refusal == *refusal)
            continue;
        AddNewRefusal(groups, root, result, *refusal);
    }
    m_Logged = std::move(logged);
    for (const NewRefusals& group : groups)
        Logger::Log::Warning("{}", NewRefusalsLine(world, m_Assets, group));
}

void FarPlacementTracker::UpdateBuildRanks(FarPlacementResults& results)
{
    if (std::exchange(m_DropRanks, false))
        results.ClearBuildRanks();
    // The editor ranks a model only when it is over the bound, so a model under the bound reads no scene (3h).
    if (results.AnyModelOverTheBound())
    {
        if (m_ScenesChanged->exchange(false, std::memory_order_relaxed))
        {
            DropSceneRead();
            m_HasBuildCounts = false;
            results.ClearBuildRanks();
        }
        if (!m_HasBuildCounts && !m_SceneRead)
            StartSceneRead();
    }
    if (AdvanceBuildCount())
    {
        results.SetBuildRanks(RanksOf(m_CountingCounts));
        m_CountingCounts.clear();
    }
}

void FarPlacementTracker::DropSceneRead()
{
    if (m_SceneRead)
        m_SceneRead->Cancelled.store(true, std::memory_order_relaxed);
    if (m_SceneReadTask.IsValid())
        m_DroppedReads.push_back(std::move(m_SceneReadTask));
    m_SceneReadTask = {};
    m_SceneRead.reset();
    m_CountingCounts.clear();
    m_NextSceneToCount = 0;
}

void FarPlacementTracker::StartSceneRead()
{
    std::shared_ptr<FarBuildSceneRead> read = StartFarBuildSceneRead(m_Assets, {}, {});
    m_SceneRead = read;
    m_NextSceneToCount = 0;
    m_CountingCounts.clear();
    m_SceneReadTask = EngineCore::GetInstance().GetJobSystem().Submit([read] { ReadBuildScenes(*read); });
}

bool FarPlacementTracker::AdvanceBuildCount()
{
    if (!m_SceneRead || m_HasBuildCounts || !m_SceneReadTask.IsDone())
        return false;
    if (m_NextSceneToCount < m_SceneRead->Documents.size())
    {
        Engine::Renderer::CountFarCombinations(m_SceneRead->Documents[m_NextSceneToCount++],
                                               m_Services.GetMeshGPURegistry(), m_Assets, m_CountingCounts);
        return false;
    }
    m_HasBuildCounts = true;
    m_SceneRead.reset();
    return true;
}

} // namespace GameEngine::Editor
