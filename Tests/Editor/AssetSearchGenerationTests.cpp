// An asset picker's search that a newer search replaces adds nothing to the newer search's status line
// and delivers no last batch, also when its listing job finishes after the newer search began.

#include <gtest/gtest.h>

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AssetSearchProvider.h"
#include "JobSystem/WorkStealingThreadPool.h"

#include "../TestTempDir.h"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

using namespace GameEngine;

namespace
{

// How long the test waits for a job to reach a point or for a search to deliver.
constexpr std::chrono::seconds kWaitTimeout{10};

// A file read that waits until the test opens the gate.
class ReadGate
{
public:
    void Wait()
    {
        std::unique_lock lock(m_Mutex);
        ++m_Waiting;
        m_Changed.notify_all();
        m_Changed.wait(lock, [this] { return m_Open; });
    }

    bool WaitForReader()
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, kWaitTimeout, [this] { return m_Waiting > 0; });
    }

    void Open()
    {
        std::lock_guard lock(m_Mutex);
        m_Open = true;
        m_Changed.notify_all();
    }

private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    int m_Waiting = 0;
    bool m_Open = false;
};

// The batches one search delivers, with whether each was its last.
struct DeliveredBatches
{
    std::mutex Mutex;
    std::condition_variable Delivered;
    std::vector<std::vector<SearchResultItem>> Batches;
    std::vector<bool> Complete;

    ISearchProvider::ResultSink Sink()
    {
        return [this](std::vector<SearchResultItem> batch, bool isComplete) {
            std::lock_guard lock(Mutex);
            Batches.push_back(std::move(batch));
            Complete.push_back(isComplete);
            Delivered.notify_all();
        };
    }

    bool WaitForLastBatch()
    {
        std::unique_lock lock(Mutex);
        return Delivered.wait_for(lock, kWaitTimeout, [this] { return !Complete.empty() && Complete.back(); });
    }

    std::vector<SearchResultItem> Results()
    {
        std::lock_guard lock(Mutex);
        std::vector<SearchResultItem> results;
        for (const std::vector<SearchResultItem>& batch : Batches)
            results.insert(results.end(), batch.begin(), batch.end());
        return results;
    }
};

class AssetSearchGeneration : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Root = TestUtils::MakeUniqueTempDirectory("ge_asset_search_generation");
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
        const std::filesystem::path project = m_Root / "Assets";
        std::filesystem::create_directories(project, ec);
        std::ofstream(project / "hills.png", std::ios::binary) << "DUMMY";

        m_RegistryPool = std::make_unique<JobSystem::WorkStealingThreadPool>(2);
        ASSERT_TRUE(m_Registry.Initialize(project, m_RegistryPool.get()));
        (void)m_Registry.ScanDirectoryAsync(project, true).get();
    }

    void TearDown() override
    {
        m_ListingPool.reset();
        m_Registry.Shutdown();
        m_RegistryPool.reset();
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    std::filesystem::path m_Root;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_RegistryPool;
    // One worker: a second listing job starts only after the first one ends.
    std::unique_ptr<JobSystem::WorkStealingThreadPool> m_ListingPool =
        std::make_unique<JobSystem::WorkStealingThreadPool>(1);
    AssetRegistry m_Registry;
};

// The image waits behind "Show all images" once its file is read, and its read waits on the gate.
TEST_F(AssetSearchGeneration, AJobOfAReplacedSearchDeliversAndCountsNothing)
{
    auto gate = std::make_shared<ReadGate>();
    AssetSearchProvider provider(&m_Registry);
    provider.SetTypeFilter({AssetType::Texture});
    provider.SetListPreference(
        [gate](const AssetIndexRecord&, AssetSearchProvider::ListingRead read) {
            if (read == AssetSearchProvider::ListingRead::CachedOnly)
                return AssetSearchProvider::Listing{.Listed = false, .Pending = true};
            gate->Wait();
            return AssetSearchProvider::Listing{.Listed = false};
        },
        {.Listed = "heightmaps", .All = "all images"}, *m_ListingPool);

    DeliveredBatches replaced;
    provider.BeginSearch("", replaced.Sink());
    ASSERT_TRUE(gate->WaitForReader()) << "the first search's job never read the file";
    DeliveredBatches newest;
    provider.CancelSearch();
    provider.BeginSearch("", newest.Sink());
    gate->Open();

    ASSERT_TRUE(newest.WaitForLastBatch()) << "the newest search delivered no last batch";
    {
        std::lock_guard lock(replaced.Mutex);
        EXPECT_EQ(replaced.Complete, std::vector<bool>{false}) << "the replaced search delivered its last batch";
    }
    const std::vector<SearchResultItem> results = newest.Results();
    ASSERT_FALSE(results.empty());
    EXPECT_EQ(results.back().Label, "Show all images (1)");
    EXPECT_EQ(provider.FormatResultSummary(results), "No results found. 1 more in all images");
}

} // namespace
