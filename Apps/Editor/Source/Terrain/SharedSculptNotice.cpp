#include "Terrain/SharedSculptNotice.h"

#include "Assets/AssetPathKey.h"
#include "Editor/Entities/EntityDisplayName.h"
#include "Scene/SceneDocumentManager.h"
#include "Terrain/ChangedTerrainFile.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Terrain/Terrain.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "JobSystem/CoalescedJobs.h"
#include "JobSystem/JobChannel.h"
#include "Logger/Logger.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainService.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <format>
#include <optional>
#include <string>
#include <utility>

namespace GameEngine::Editor
{

namespace
{

constexpr std::size_t kMaxNamedFiles = 3;

bool Contains(const std::vector<GUID>& guids, const GUID& guid)
{
    return std::ranges::find(guids, guid) != guids.end();
}

// The scenes and prefabs of the project that name `sculpt` in their own file. The registry reads each file that it has
// not read since the last change, so the first search of a session can take seconds.
std::vector<GUID> FindUsers(AssetRegistry& registry, const GUID& sculpt, const std::atomic<bool>& abort)
{
    std::vector<GUID> users;
    for (const AssetType type : {AssetType::Scene, AssetType::Prefab})
    {
        for (const GUID& asset : registry.GetProjectAssetsByType(type))
        {
            if (abort.load(std::memory_order_relaxed))
                return {};
            const auto named = registry.GetDependencies(asset);
            if (std::ranges::find(named, sculpt) != named.end())
                users.push_back(asset);
        }
    }
    return users;
}

// The name of a terrain modifier or a planet of `world` that names `sculpt`; empty when none does.
std::string OwnerOf(ECS::World& world, const GUID& sculpt)
{
    std::optional<ECS::EntityHandle> owner;
    TerrainECS::ForEachZoneKind([&]<typename TZone>()
    {
        world.Query<ECS::Read<TZone>>().IncludeDisabled().Each(
            [&](ECS::EntityHandle entity, const TZone& zone)
            {
                if (!owner && zone.PayloadRef.ToGuid() == sculpt)
                    owner = entity;
            });
    });
    world.Query<ECS::Read<Components::Terrain>>().IncludeDisabled().Each(
        [&](ECS::EntityHandle planet, const Components::Terrain& terrain)
        {
            if (!owner && terrain.HeightLayerGuid.ToGuid() == sculpt)
                owner = planet;
        });
    return owner ? EntityDisplayName(world, *owner) : std::string();
}

} // namespace

// One search at a time: each one asks for the same files.
struct SharedSculptNotice::Searches
{
    explicit Searches(JobSystem::WorkStealingThreadPool& pool)
        : Channel(pool, JobSystem::JobChannelDesc{.Name = "Shared sculpts", .MaxRunning = 1})
    {
    }

    JobSystem::JobChannel Channel;
    JobSystem::CoalescedJobs<GUID, std::vector<GUID>, JobSystem::JobChannel> Jobs;
};

SharedSculptNotice::SharedSculptNotice() = default;

SharedSculptNotice::~SharedSculptNotice()
{
    EndProject();
}

void SharedSculptNotice::EndProject()
{
    if (m_Searches)
        m_Searches->Jobs.AbortAllAndWait();
    m_Searches.reset();
    m_LookedAt.clear();
    m_Told.clear();
}

void SharedSculptNotice::Update(ECS::World& world, SceneDocumentManager& document)
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets)
        return;
    if (const std::uint64_t generation = world.GetLifecycleResetGeneration(); generation != m_WorldGeneration)
    {
        m_WorldGeneration = generation;
        m_LookedAt.clear();
        if (m_Searches)
            m_Searches->Jobs.AbortAll();
    }
    if (m_Searches)
    {
        const std::optional<std::filesystem::path>& openScene = document.GetScenePath();
        m_Searches->Jobs.TakeFinished([&](const GUID& sculpt, std::vector<GUID>&& users)
                                      { Tell(world, sculpt, users, openScene ? &*openScene : nullptr, *assets); });
        m_Searches->Jobs.StartWaitingRequests();
    }
    const std::vector<GUID> unsaved = FindNewUnsavedSculpts(world, assets->GetRegistry());
    if (unsaved.empty())
        return;
    const std::vector<GUID> savedInPlace = document.FindTerrainDataSavedInPlace();
    for (const GUID& sculpt : unsaved)
        if (Contains(savedInPlace, sculpt) && !Contains(m_Told, sculpt))
            StartSearch(sculpt, assets->GetRegistry());
}

std::vector<GUID> SharedSculptNotice::FindNewUnsavedSculpts(ECS::World& world, const AssetRegistry& registry)
{
    std::vector<GUID> sculpts;
    const TerrainECS::TerrainService* service = TerrainECS::TerrainService::TryGet();
    if (!service)
        return sculpts;
    const bool hasUnsavedPlanet = service->AnyPlanetHeightLayerNeedsSave(world);
    // After a save, another scene can begin to use the file. The next stroke then asks again.
    std::erase_if(m_LookedAt, [&](const GUID& sculpt)
                  {
                      const TerrainECS::TerrainZonePayload* payload = service->GetZonePayload(sculpt);
                      return payload ? !payload->NeedsSave : !hasUnsavedPlanet;
                  });
    const auto add = [&](const GUID& sculpt)
    {
        if (Contains(m_LookedAt, sculpt) || !registry.HasAssetMetadata(sculpt))
            return;
        m_LookedAt.push_back(sculpt);
        sculpts.push_back(sculpt);
    };
    if (const std::uint64_t epoch = service->GetZonePayloadEditEpoch(); epoch != m_ZoneEditEpoch)
    {
        m_ZoneEditEpoch = epoch;
        TerrainECS::ForEachZoneKind([&]<typename TZone>()
        {
            world.Query<ECS::Read<TZone>>().IncludeDisabled().Each(
                [&](const TZone& zone)
                {
                    const GUID sculpt = zone.PayloadRef.ToGuid();
                    const TerrainECS::TerrainZonePayload* payload = service->GetZonePayload(sculpt);
                    if (payload && payload->NeedsSave)
                        add(sculpt);
                });
        });
    }
    if (hasUnsavedPlanet)
        world.Query<ECS::Read<Components::Terrain>>().IncludeDisabled().Each(
            [&](ECS::EntityHandle planet, const Components::Terrain& terrain)
            {
                const GUID sculpt = terrain.HeightLayerGuid.ToGuid();
                if (service->PlanetHeightLayerNeedsSave(planet, sculpt))
                    add(sculpt);
            });
    return sculpts;
}

void SharedSculptNotice::StartSearch(const GUID& sculpt, AssetRegistry& registry)
{
    if (!m_Searches)
        m_Searches = std::make_unique<Searches>(EngineCore::GetInstance().GetJobSystem());
    m_Searches->Jobs.Request(m_Searches->Channel, sculpt,
                             [&registry, sculpt]
                             {
                                 return [&registry, sculpt](const std::atomic<bool>& abort)
                                 { return FindUsers(registry, sculpt, abort); };
                             });
}

void SharedSculptNotice::Tell(ECS::World& world, const GUID& sculpt, const std::vector<GUID>& users,
                              const std::filesystem::path* openScene, const AssetManager& assets)
{
    // A Save As during the search wrote the strokes into a new file.
    const std::string owner = OwnerOf(world, sculpt);
    if (owner.empty() || Contains(m_Told, sculpt))
        return;
    const AssetRegistry& registry = assets.GetRegistry();
    std::vector<std::filesystem::path> files;
    for (const GUID& user : users)
    {
        AssetMetadata metadata{};
        if (registry.TryGetAssetMetadata(user, metadata) &&
            !(openScene && AssetPathKey(metadata.Path) == AssetPathKey(*openScene)))
            files.push_back(std::move(metadata.Path));
    }
    AssetMetadata sculptMetadata{};
    if (files.empty() || !registry.TryGetAssetMetadata(sculpt, sculptMetadata))
        return;
    m_Told.push_back(sculpt);
    std::ranges::sort(files);
    std::vector<std::string> names;
    for (std::size_t index = 0; index < std::min(files.size(), kMaxNamedFiles); ++index)
        names.push_back(PathToUtf8(files[index].filename()));
    if (files.size() > kMaxNamedFiles)
        names.push_back(std::format("{} more", files.size() - kMaxNamedFiles));
    Logger::Log::Warning("{} also {} {}. A save of your strokes on it changes the terrain there too.",
                         Join(names, ", ", " and "), files.size() == 1 ? "uses" : "use",
                         DescribeChangedTerrainFiles(std::array{
                             ChangedTerrainFile{.Path = sculptMetadata.Path, .Owner = owner}}));
}

} // namespace GameEngine::Editor
