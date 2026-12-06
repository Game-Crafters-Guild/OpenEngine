#pragma once

// The far forms of a packaged game (designs/rendering/far-representation.md, 3f): the build ranks from the list of
// built combinations, and the check of each admitted far form's file. It reads no far form for the draw.

#include "AssetCore/GUID.h"
#include "Assets/FarRepresentationCache.h"
#include "ECS/ECS.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"
#include "JobSystem/TaskHandle.h"
#include "Types/Types.h"

#include <filesystem>
#include <memory>
#include <span>
#include <utility>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine
{
class AssetRegistry;
}

namespace GameEngine::Engine::Renderer
{

struct FarPlacementResult;

class PackagedFarForms
{
  public:
    /// Reads the list of built combinations under `assetRoot` and checks each packed file against the list's key, on a
    /// job of `jobs`. With no list (the editor's asset root has none) it gives no ranks and checks nothing; a list that
    /// does not read logs one warning and checks nothing.
    PackagedFarForms(std::filesystem::path assetRoot, const AssetRegistry& registry,
                     JobSystem::WorkStealingThreadPool& jobs);
    /// Waits for the read job.
    ~PackagedFarForms();
    PackagedFarForms(const PackagedFarForms&) = delete;
    PackagedFarForms& operator=(const PackagedFarForms&) = delete;

    /// True once the read job ended and a list was read.
    bool HasList() const;

    /// The placements of each listed far form in the built platform's scenes, for FarPlacementResults::SetBuildRanks;
    /// empty until HasList.
    Vector<FarCombinationRank> BuildRanks() const;

    /// Checks the far forms that `results` admit (FarPlacementResults::All). Logs once per far form a warning when its
    /// file does not read or the list does not hold it, and a line when the build did not bake it (NotFar), each with
    /// the fix; and one count line when the counts change. Does nothing until HasList.
    void Check(std::span<const std::pair<ECS::EntityHandle, FarPlacementResult>> results);

  private:
    struct ReadState;
    // Each admitted far form counted once.
    struct Counts
    {
        uint32 Admitted = 0;
        uint32 Read = 0;
        uint32 NoMatch = 0;
        uint32 NotFar = 0;
        uint32 Missing = 0;

        bool operator==(const Counts&) const = default;
    };

    // The read job: the list, then the check of each packed far form's file.
    static void ReadPackage(ReadState& state);
    // Counts one admitted far form and logs its line the first time it is missing or not built.
    void CheckFarForm(const FarPlacementResult& result, Counts& counts);
    // True the first time it is called for `identity`: the far form's line goes to the Log once.
    bool IsFirstLineOf(uint64 identity);

    const AssetRegistry& m_Registry;
    std::shared_ptr<ReadState> m_Read;
    JobSystem::TaskHandle m_ReadTask;
    // The identities whose line the Log holds, in order.
    Vector<uint64> m_Logged;
    Counts m_Counts;
    bool m_HasCounts = false;
};

} // namespace GameEngine::Engine::Renderer
