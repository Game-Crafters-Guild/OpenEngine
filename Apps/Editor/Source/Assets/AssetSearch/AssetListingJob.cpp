#include "AssetListingJob.h"

#include "Assets/AssetRegistry.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"

#include <utility>

namespace GameEngine
{

AssetListingJob::AssetListingJob(std::vector<AssetIndexRecord> records, AssetSearchProvider::ListPreference preference,
                                 AssetSearchRows rows, std::shared_ptr<AssetSearchCounts> counts, uint64_t generation,
                                 ISearchProvider::ResultSink sink)
    : m_Records(std::move(records))
    , m_Preference(std::move(preference))
    , m_Rows(std::move(rows))
    , m_Counts(std::move(counts))
    , m_Generation(generation)
    , m_Sink(std::move(sink))
{
}

void AssetListingJob::Start(std::shared_ptr<AssetListingJob> job, JobSystem::WorkStealingThreadPool& jobs)
{
    if (job->m_Records.empty())
    {
        job->Run();
        return;
    }
    const JobSystem::TaskHandle task = jobs.Submit([job]() { job->Run(); });
    if (task.IsValid() && !task.IsCancelled())
        return;
    Logger::Log::Warning("AssetListingJob: the job system refused the listing job; the picker reads the files now");
    job->Run();
}

void AssetListingJob::Run()
{
    AssetSearchCounts::Counts counts;
    for (const AssetIndexRecord& record : m_Records)
    {
        if (!m_Counts->IsCurrent(m_Generation))
            return;
        m_Rows.Add(record, m_Preference(record, AssetSearchProvider::ListingRead::ReadFiles), counts);
    }
    if (!m_Counts->Add(m_Generation, counts))
        return;
    std::vector<SearchResultItem> items = m_Rows.TakeSorted();
    m_Rows.AppendActionRow(items, m_Counts->Read().HiddenMatches);
    m_Sink(std::move(items), /*isComplete=*/true);
}

} // namespace GameEngine
