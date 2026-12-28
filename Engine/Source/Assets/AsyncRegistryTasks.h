#pragma once

#include "AssetCore/AssetTypes.h"
#include "Assets/AssetRegistry.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/TaskTypes.h"
#include "Types/PathUtils.h"
#include "Types/Types.h"
#include <atomic>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine
{

// Use fully qualified JobSystem types to avoid conflicts

// Forward declarations
class AssetRegistry;

/// The registry's name for the file at `path`: its file name as spelled, without the whole registered
/// extension (`Marsh.daycycle.json` is "Marsh", `Hero.v2.png` is "Hero.v2"). AssetMetadata::Extension
/// holds that extension, so the name and the extension spell the file once.
inline String RegistryAssetName(const std::filesystem::path& path)
{
    return GetAssetNameFromPath(PathToUtf8(path.filename()));
}

/**
 * @brief What one stage of a scan hands to the next: its output and the gaps in it when Complete, else why
 * the scan stopped.
 * A Cancelled or Failed stage passes its status and error text on, so the scan's future reports them.
 */
template <typename T>
struct AssetScanStageResult
{
    AssetScanStatus Status = AssetScanStatus::Failed;
    T Output;
    AssetScanGaps Gaps;
    std::string Error;
};

/**
 * Cached stats captured during directory iteration. Populated from the
 * directory_entry while the iterator is still hot — avoids the extra
 * stat syscalls that would otherwise fire when the metadata pipeline
 * later asks for last_write_time / file_size on each path. Phase 5.1
 * "stat collapse" optimization.
 *
 * If hasCachedStats is false (the iterator could not read the stats), the
 * consumer reads them again from the path.
 */
struct ScannedFileInfo
{
    std::filesystem::path path;
    std::filesystem::file_time_type lastModified{};
    uintmax_t fileSize = 0;
    bool hasCachedStats = false;
};

/**
 * @brief Directory Scan Task - Recursively scans directories for assets
 * Runs on background thread, 10-100ms execution time
 */
class DirectoryScanTask
{
  public:
    DirectoryScanTask(const std::filesystem::path& directory,
                      bool recursive,
                      const AssetIgnoreRules& ignoreRules,
                      std::promise<AssetScanStageResult<Vector<ScannedFileInfo>>> foundAssetsPromise,
                      std::shared_ptr<const std::atomic<bool>> cancelRequested,
                      std::unordered_map<std::string, int64_t> snapshotDirMtimes = {});

    void operator()();

  private:
    bool IsCancelled() const { return m_CancelRequested->load(); }

    std::filesystem::path m_Directory;
    bool m_Recursive;
    AssetIgnoreRules m_IgnoreRules;
    std::promise<AssetScanStageResult<Vector<ScannedFileInfo>>> m_FoundAssetsPromise;
    std::shared_ptr<const std::atomic<bool>> m_CancelRequested;

    // C.2: per-subdirectory mtime map from the warm-start snapshot.
    // When a directory_iterator visits a subdir whose canonical-rel
    // path is in this map AND its current mtime matches, the subtree
    // recursion is disabled — its files were proven snapshot-current
    // at the previous Shutdown and are already in the registry maps
    // from PopulateHotCachesFromSource.
    std::unordered_map<std::string, int64_t> m_SnapshotDirMtimes;

    // Helper methods
    // Adds the files of the directory to `assets`. Returns what it could not read.
    AssetScanGaps ScanTree(Vector<ScannedFileInfo>& assets) const;
};

/**
 * @brief Metadata Batch Processing Task - Processes multiple asset metadata files
 * Runs on worker thread, 5-20ms execution time
 */
class MetadataBatchProcessingTask
{
  public:
    MetadataBatchProcessingTask(JobSystem::WorkStealingThreadPool& jobSystem,
                                std::future<AssetScanStageResult<Vector<ScannedFileInfo>>> assetInfosFuture,
                                AssetRegistry& registry,
                                std::promise<AssetScanStageResult<Vector<AssetMetadata>>> processedMetadataPromise,
                                std::filesystem::path mountRoot,
                                std::unordered_map<std::string, AssetRegistry::SnapshotFingerprint> snapshotByPath,
                                std::shared_ptr<const std::atomic<bool>> cancelRequested);

    void operator()();

  private:
    bool IsCancelled() const { return m_CancelRequested->load(); }
    bool ProcessChunk(const Vector<ScannedFileInfo>& assetInfos, size_t chunk, Vector<AssetMetadata>& out) const;

    // The pool this stage runs on; its chunks fan out over the same pool.
    JobSystem::WorkStealingThreadPool& m_JobSystem;
    std::future<AssetScanStageResult<Vector<ScannedFileInfo>>> m_AssetInfosFuture;
    AssetRegistry& m_Registry;
    std::promise<AssetScanStageResult<Vector<AssetMetadata>>> m_ProcessedMetadataPromise;
    std::shared_ptr<const std::atomic<bool>> m_CancelRequested;

    // Warm-start snapshot data. The worker pool skips a file whose (mtime, size)
    // match the snapshot and whose store row existed at load: the registry holds it.
    std::filesystem::path m_MountRoot;
    std::unordered_map<std::string, AssetRegistry::SnapshotFingerprint> m_SnapshotByPath;
};

/**
 * @brief Registry Update Task - Updates registry with processed metadata
 * Runs on main thread, 1-2ms execution time
 */
class RegistryUpdateTask
{
  public:
    // scanRoot: the directory this scan covered. After the final register
    // batch commits (and before the count promise resolves) the task hands
    // it to AssetRegistry::ReconcileDerivedSourceAfterScan — a full-mount
    // scan matches its source's root and reconciles; partial scans match
    // nothing. A cancelled scan skips the reconcile.
    RegistryUpdateTask(JobSystem::WorkStealingThreadPool& jobSystem,
                       std::future<AssetScanStageResult<Vector<AssetMetadata>>> metadataFuture,
                       AssetRegistry& registry,
                       std::promise<AssetScanResult> registeredCountPromise,
                       std::filesystem::path scanRoot,
                       std::shared_ptr<const std::atomic<bool>> cancelRequested,
                       AssetRegistry::ScanRead scanRead);

    // Ends the scan's read, then resolves the scan's future as its last step.
    void operator()();

  private:
    AssetScanResult Register();
    bool IsCancelled() const { return m_CancelRequested->load(); }
    bool RegisterChunk(Vector<AssetMetadata>& metadataList, size_t chunk,
                       std::atomic<size_t>& registeredCount);

    // The pool this stage runs on; its chunks fan out over the same pool.
    JobSystem::WorkStealingThreadPool& m_JobSystem;
    std::future<AssetScanStageResult<Vector<AssetMetadata>>> m_MetadataFuture;
    AssetRegistry& m_Registry;
    std::promise<AssetScanResult> m_RegisteredCountPromise;
    std::filesystem::path m_ScanRoot;
    std::shared_ptr<const std::atomic<bool>> m_CancelRequested;
    // Opened before the scan's walk. Declared after the promise: a task destroyed unrun ends the
    // read before the broken promise wakes AssetRegistry::Shutdown.
    AssetRegistry::ScanRead m_ScanRead;
};

/**
 * @brief Asset Registry Pipeline Coordinator - Manages async registry operations
 */
class AsyncRegistryCoordinator
{
  public:
    AsyncRegistryCoordinator(AssetRegistry& registry, JobSystem::WorkStealingThreadPool& jobSystem);

    /**
     * @brief Start async directory scanning
     */
    std::future<AssetScanResult> ScanDirectoryAsync(const std::filesystem::path& directory, bool recursive = true);

    /**
     * @brief Stop every scan this coordinator started, and stop at once every scan started later. Each stage
     * stops at its next file or chunk boundary and reports AssetScanStatus::Cancelled. A scan's future
     * resolves only after all of the scan's tasks are done with the registry.
     */
    void CancelScans();

  private:
    AssetRegistry& m_Registry;
    JobSystem::WorkStealingThreadPool& m_JobSystem;
    // Shared by every task of every scan this coordinator starts; the tasks' references keep it
    // alive past the coordinator.
    std::shared_ptr<std::atomic<bool>> m_CancelRequested = std::make_shared<std::atomic<bool>>(false);

    // Helper methods
    JobSystem::TaskHandle SubmitDirectoryScanTask(const std::filesystem::path& directory, bool recursive,
                                                  std::promise<AssetScanStageResult<Vector<ScannedFileInfo>>> foundAssetsPromise);
    void SubmitRegistryUpdateTask(std::future<AssetScanStageResult<Vector<AssetMetadata>>> metadataFuture,
                                  std::promise<AssetScanResult> registeredCountPromise,
                                  const std::filesystem::path& scanRoot, const JobSystem::TaskHandle& metadataStage,
                                  AssetRegistry::ScanRead scanRead);
};

/**
 * @brief Registry Performance Monitor - Tracks async operation performance
 */
struct RegistryPerformanceStats
{
    size_t totalFilesScanned{0};
    size_t totalAssetsRegistered{0};
    uint64_t averageScanTimeMicros{0};
    uint64_t averageMetadataProcessingTimeMicros{0};
    uint64_t totalScanTimeMicros{0};
    std::chrono::time_point<std::chrono::high_resolution_clock> lastScanTime;
};

class RegistryPerformanceMonitor
{
  public:
    void RecordScanOperation(size_t filesScanned, uint64_t timeMicros);
    void RecordMetadataOperation(size_t assetsProcessed, uint64_t timeMicros);
    const RegistryPerformanceStats& GetStats() const { return m_Stats; }
    void Reset();

  private:
    RegistryPerformanceStats m_Stats;
    std::mutex m_StatsMutex;
};

} // namespace GameEngine
