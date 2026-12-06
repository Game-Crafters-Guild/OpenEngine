#pragma once

#include "AssetSearchCounts.h"
#include "AssetSearchRows.h"
#include "Assets/AssetSearchProvider.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine
{

struct AssetIndexRecord;

// The last batch of a search: the rows from files. It asks the list preference again with file reads
// for the listings the search left pending, and delivers the batch unless a newer search or a cancel
// came first. It holds copies only: it never reads the provider, the field or the registry.
class AssetListingJob
{
public:
    AssetListingJob(std::vector<AssetIndexRecord> records, AssetSearchProvider::ListPreference preference,
                    AssetSearchRows rows, std::shared_ptr<AssetSearchCounts> counts, uint64_t generation,
                    ISearchProvider::ResultSink sink);

    // Runs `job` here when no listing is pending, else on `jobs`, or here when the job system refuses work.
    static void Start(std::shared_ptr<AssetListingJob> job, JobSystem::WorkStealingThreadPool& jobs);

private:
    void Run();

    std::vector<AssetIndexRecord> m_Records;
    AssetSearchProvider::ListPreference m_Preference;
    AssetSearchRows m_Rows;
    std::shared_ptr<AssetSearchCounts> m_Counts;
    uint64_t m_Generation = 0;
    ISearchProvider::ResultSink m_Sink;
};

} // namespace GameEngine
