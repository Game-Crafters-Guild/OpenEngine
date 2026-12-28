#pragma once

#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetLoadStep.h"
#include "Types/ByteBuffer.h"
#include "Types/Types.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace GameEngine
{

// Forward declarations
class AssetIOService;
class AssetManager;
class AssetRegistry;

/**
 * @brief Builds the per-asset load pipeline: the reads of the AssetIOService,
 * then one merged processing+registration job on the JobSystem (read, then
 * queue: no dependency-graph edges).
 */
class AssetBatchCoordinator
{
  public:
    AssetBatchCoordinator(AssetManager& assetManager, AssetIOService& ioService);

    /**
     * @brief Kick off the read -> Background-decode pipeline for one asset.
     * The caller supplies the (already registry-validated) metadata; this
     * hand-off is a cancel check plus an AssetIOService queue push — cheap
     * and non-blocking, safe to call inline from the submitting thread.
     *
     * Exactly one of the callbacks eventually fires:
     * - onComplete with the loaded asset, or null when processing failed.
     * - onFailure when no decode ran (read failure, cancellation,
     *   AssetIOService stopped) or when the decode threw.
     *
     * cancelRequested is the in-flight entry's cancel flag (null = not
     * cancellable): a load whose flag is set is withdrawn at the earliest
     * checkpoint — before the read is queued, when a reader claims it, before
     * the decode is queued, or inside the decode before the asset is
     * registered. AssetIOService::CancelRequest withdraws it while it is queued.
     */
    void LoadAsset(const AssetMetadata& metadata, std::shared_ptr<const std::atomic<AssetLoadPriority>> priority,
                   std::shared_ptr<std::atomic<bool>> cancelRequested,
                   Function<void(const SharedPtr<Asset>&)> onComplete,
                   Function<void(const String&)> onFailure);

  private:
    AssetManager& m_AssetManager;
    AssetIOService& m_IOService;
};

/**
 * @brief Decode raw file bytes into a fresh, UNREGISTERED asset instance
 * (create + LoadFromData/type-specific load + PostLoad) — the same
 * type-routing the initial-load decode job uses, minus the loaded-map
 * registration. The async reload pipeline runs this on a worker to stage the
 * changed file's payload, then adopts it into the live asset on the main
 * thread. Returns null on decode failure; never throws.
 *
 * Takes ownership of `data`: an audio payload keeps the buffer as its encoded data,
 * so the caller moves the read bytes in rather than copying them.
 *
 * `cancelRequested` is the reload generation's flag, published for the decode's
 * call tree (see ScopedAssetDecodeCancellation) so long-running work such as the
 * texture cook abandons itself when the reload is superseded or shut down.
 */
SharedPtr<Asset> DecodeAssetPayload(AssetManager& assetManager, const GUID& assetGuid,
                                    const AssetMetadata& metadata, ByteBuffer data,
                                    const std::shared_ptr<std::atomic<bool>>& cancelRequested = {});

/// AssetIOService::ReadRequest::NextLoadStep of a load or reload of `metadata`: its parser's
/// AssetParser::NextLoadStep with the asset registry; null when no parser takes the path. `heldPayload` is
/// the AssetLoadState::HeldPayload of a reload.
Function<AssetLoadStep(AssetLoadState&)> MakeLoadStep(AssetManager& assetManager, const AssetMetadata& metadata,
                                                      String heldPayload = {});

/**
 * @brief Asset task performance monitor for optimization and debugging
 *
 * Tracks performance metrics for asset loading operations.
 */
class AssetTaskPerformanceMonitor
{
  public:
    struct TaskMetrics
    {
        double averageExecutionTimeMs;
        double maxExecutionTimeMs;
        double minExecutionTimeMs;
        size_t totalExecutions;
        size_t failureCount;
        double successRate;
    };

    struct PipelineMetrics
    {
        TaskMetrics fileIOMetrics;
        TaskMetrics parsingMetrics;
        TaskMetrics registrationMetrics;
        double totalPipelineTimeMs;
        size_t concurrentPipelines;
    };

    static AssetTaskPerformanceMonitor& GetInstance();

    void RecordTaskExecution(const std::string& taskType, double executionTimeMs, bool success);
    TaskMetrics GetTaskMetrics(const std::string& taskType) const;
    PipelineMetrics GetPipelineMetrics() const;
    void ResetMetrics();

    // Performance validation
    bool ValidatePerformanceTargets() const;
    std::string GeneratePerformanceReport() const;

  private:
    AssetTaskPerformanceMonitor() = default;

    struct TaskStats
    {
        std::vector<double> executionTimes;
        size_t failureCount{0};
        mutable std::mutex mutex;
    };

    std::unordered_map<std::string, TaskStats> m_TaskStats;
    mutable std::mutex m_StatsMutex;
};

} // namespace GameEngine
