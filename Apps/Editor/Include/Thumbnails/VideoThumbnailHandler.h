#pragma once

#include "Thumbnails/AssetThumbnailHandler.h"
#include "Types/FlatMap.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine
{

// Generates thumbnails for video files by extracting a representative frame.
// Seeks past black/dark intro frames to find a visually meaningful thumbnail.
// Results are cached as PNGs in the thumbnail cache directory.
class VideoThumbnailHandler : public AssetThumbnailHandler
{
public:
    /// Extracts frames on `jobs`, which must outlive the extractions it runs.
    explicit VideoThumbnailHandler(JobSystem::WorkStealingThreadPool& jobs);
    ~VideoThumbnailHandler() override = default;

    void SetCacheRoot(const std::filesystem::path& root) override { m_CacheRoot = root; }

    std::string GetOrRequest(const std::filesystem::path& assetPath,
                             int desiredSize,
                             std::function<void(const std::string& relPath)> onReady,
                             bool StaticModelListThumbnail = false) override;

private:
    std::filesystem::path GetCachePath(const std::filesystem::path& assetPath) const;

    std::filesystem::path m_CacheRoot;

    using ReadyCallback = std::function<void(const std::string& relPath)>;

    // The extractions in flight, by source path, with the callbacks of every request that waits for
    // one. Held behind a shared_ptr so the job reaches it without `this`: the handler can be destroyed
    // while an extraction runs.
    struct InFlightState
    {
        std::mutex Mutex;
        FlatMap<std::string, std::vector<ReadyCallback>> InFlight;
    };

    JobSystem::WorkStealingThreadPool& m_Jobs;

    std::shared_ptr<InFlightState> m_State = std::make_shared<InFlightState>();
};

} // namespace GameEngine
