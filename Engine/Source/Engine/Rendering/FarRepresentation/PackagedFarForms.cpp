#include "PackagedFarForms.h"

#include "Assets/AssetRegistry.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Types/FlatMap.h"

#include <algorithm>
#include <string>

namespace GameEngine::Engine::Renderer
{

// What the read job found: the list, and for each packed far form the status of its file. The frame thread reads it
// only after the job ended.
struct PackagedFarForms::ReadState
{
    std::filesystem::path AssetRoot;
    bool HasList = false;
    Vector<FarFormBuildEntry> Entries;
    // By identity: the entry's index and, when it is packed, the status of its file.
    FlatMap<uint64, std::pair<std::size_t, FarFormStatus>> ByIdentity;
};

void PackagedFarForms::ReadPackage(ReadState& state)
{
    const FarFormBuildListStatus list = ReadFarFormBuildList(FarFormBuildListFile(state.AssetRoot), state.Entries);
    if (list == FarFormBuildListStatus::Damaged)
        Logger::Log::Warning("Impostors: the list of built impostors does not read, so every placement draws its mesh "
                             "levels. Rebuild the content.");
    if (list != FarFormBuildListStatus::Read)
        return;
    for (std::size_t index = 0; index < state.Entries.size(); ++index)
    {
        const FarFormBuildEntry& entry = state.Entries[index];
        const uint64 identity = ComputeFarIdentityHash(entry.Model, entry.Combination);
        FarFormStatus status = FarFormStatus::Missing;
        if (entry.State == FarFormBuildState::Packed)
            status = CheckFarFormFile(PackagedFarFormFile(state.AssetRoot, entry.Model, identity), entry.Model,
                                      entry.Combination, &entry.Key)
                         .Status;
        state.ByIdentity.InsertOrAssign(identity, {index, status});
    }
    state.HasList = true;
}

PackagedFarForms::PackagedFarForms(std::filesystem::path assetRoot, const AssetRegistry& registry,
                                   JobSystem::WorkStealingThreadPool& jobs)
    : m_Registry(registry), m_Read(std::make_shared<ReadState>())
{
    m_Read->AssetRoot = std::move(assetRoot);
    m_ReadTask = jobs.Submit([read = m_Read] { ReadPackage(*read); });
}

PackagedFarForms::~PackagedFarForms()
{
    if (m_ReadTask.IsValid())
        m_ReadTask.Wait();
}

bool PackagedFarForms::HasList() const
{
    return m_ReadTask.IsDone() && m_Read->HasList;
}

Vector<FarCombinationRank> PackagedFarForms::BuildRanks() const
{
    Vector<FarCombinationRank> ranks;
    if (!HasList())
        return ranks;
    ranks.reserve(m_Read->Entries.size());
    for (const FarFormBuildEntry& entry : m_Read->Entries)
        ranks.push_back({ComputeFarIdentityHash(entry.Model, entry.Combination), entry.Placements});
    return ranks;
}

bool PackagedFarForms::IsFirstLineOf(uint64 identity)
{
    const auto logged = std::lower_bound(m_Logged.begin(), m_Logged.end(), identity);
    if (logged != m_Logged.end() && *logged == identity)
        return false;
    m_Logged.insert(logged, identity);
    return true;
}

void PackagedFarForms::CheckFarForm(const FarPlacementResult& result, Counts& counts)
{
    const auto* listed = m_Read->ByIdentity.Find(result.Identity);
    const FarFormBuildState state = listed ? m_Read->Entries[listed->first].State : FarFormBuildState::Packed;
    if (state == FarFormBuildState::NoMatch)
    {
        ++counts.NoMatch;
        return;
    }
    if (state == FarFormBuildState::NotFar)
    {
        ++counts.NotFar;
        if (IsFirstLineOf(result.Identity))
            Logger::Log::Info("Impostors: the impostor of {} is not in the build, because no placement of it in the "
                              "built scenes can be seen below its switch size, so its placements draw their mesh levels. "
                              "If a camera goes farther from it, put an object at the farthest place that the camera "
                              "goes in the scene, or ship the model's prefab by an Always rule, and build again.",
                              DescribeFarForm(m_Registry, result.Model, result.Placement.Combination));
        return;
    }
    if (listed && listed->second == FarFormStatus::Hit)
    {
        ++counts.Read;
        return;
    }
    ++counts.Missing;
    if (!IsFirstLineOf(result.Identity))
        return;
    const std::string name = DescribeFarForm(m_Registry, result.Model, result.Placement.Combination);
    if (listed)
        Logger::Log::Warning("Impostors: the impostor of {} does not read ({}), so its placements draw their mesh "
                             "levels. Rebuild the content.",
                             name, FarFormStatusWords(listed->second));
    else
        Logger::Log::Warning("Impostors: the combination {} is not in the built content, so its placements draw "
                             "their mesh levels. Place this combination in a scene that the build ships, or keep "
                             "the part's material.",
                             name);
}

void PackagedFarForms::Check(std::span<const std::pair<ECS::EntityHandle, FarPlacementResult>> results)
{
    if (!HasList())
        return;
    // One count per far form, however many placements share it.
    Vector<const FarPlacementResult*> admitted;
    for (const auto& [root, result] : results)
        if (result.Admitted)
            admitted.push_back(&result);
    std::sort(admitted.begin(), admitted.end(),
              [](const FarPlacementResult* a, const FarPlacementResult* b) { return a->Identity < b->Identity; });
    admitted.erase(std::unique(admitted.begin(), admitted.end(), [](const FarPlacementResult* a, const FarPlacementResult* b)
                               { return a->Identity == b->Identity; }),
                   admitted.end());
    Counts counts;
    counts.Admitted = static_cast<uint32>(admitted.size());
    for (const FarPlacementResult* result : admitted)
        CheckFarForm(*result, counts);
    if (m_HasCounts && counts == m_Counts)
        return;
    m_Counts = counts;
    m_HasCounts = true;
    Logger::Log::Info("Impostors: {} in use: {} read, {} with no match, {} never seen far, {} missing", counts.Admitted,
                      counts.Read, counts.NoMatch, counts.NotFar, counts.Missing);
}

} // namespace GameEngine::Engine::Renderer
