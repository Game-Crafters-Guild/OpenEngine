#pragma once

#include "AssetCore/GUID.h"
#include "Types/Types.h"

#include <atomic>
#include <filesystem>
#include <string>

namespace JobSystem
{
class WorkStealingThreadPool;
}

namespace GameEngine::FileSystem
{
class FileReadQueue;
}

namespace GameEngine::PageStreaming
{

struct HeightCookProgress;

/// Owns a folder of cooked height stores (<project>/.Cache/TerrainPages) and keeps one current
/// store per heightmap asset. Blocking: call off the pool's compute workers; Ensure serializes
/// cooks per cache folder and asset across threads and processes via a .cook.lock sidecar.
class HeightStoreCache
{
public:
    explicit HeightStoreCache(std::filesystem::path directory);

    /// What Ensure found or made.
    struct Result
    {
        std::string Error;           ///< empty on success, else the reason worded as the fix
        std::filesystem::path Store; ///< the store of the heightmap's current content
        bool Cooked = false;         ///< false when the store was already there
    };

    /// The store of `asset` from `source` on `samplesX` x `samplesZ` (0 x 0 for PNG).
    /// Cooks it when missing and reports rows read to `progress`. Serializes per folder and asset
    /// across threads and processes; `cancel` also ends the wait.
    Result Ensure(const GUID& asset, const std::filesystem::path& source, uint32 samplesX, uint32 samplesZ,
                  JobSystem::WorkStealingThreadPool* pool, FileSystem::FileReadQueue* reads,
                  const std::atomic<bool>* cancel = nullptr, HeightCookProgress* progress = nullptr) const;

private:
    std::filesystem::path m_Directory;
};

} // namespace GameEngine::PageStreaming
