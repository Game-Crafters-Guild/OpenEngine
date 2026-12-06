/**
 * @file VulkanPipelineCache.cpp
 * @brief Vulkan Pipeline Cache implementation
 */

#include "VulkanPipelineCache.h"
#include "Logger/Logger.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include <chrono>
#include <fstream>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#include <algorithm>
#include <cstring>

namespace GameEngine
{
namespace Rendering
{

VulkanPipelineCache::VulkanPipelineCache(VkDevice device)
    : VulkanPipelineCache(device, Config{})
{
}

VulkanPipelineCache::VulkanPipelineCache(VkDevice device, const Config& config)
    : m_Device(device), m_Config(config)
{
}

VulkanPipelineCache::~VulkanPipelineCache()
{
    Shutdown();
}

bool VulkanPipelineCache::Initialize()
{
    if (m_Initialized)
    {
        return true;
    }

    // A cache folder that cannot be created keeps the cache in memory: the device still starts.
    if (m_Config.PersistToDisk && !CreateCacheDirectory())
    {
        Logger::Log::Warning("PipelineCache: cannot create the cache folder {}; the pipeline cache stays in memory "
                             "for this session. Make the folder writable.",
                             PathToUtf8(m_Config.CacheDirectory));
        m_Config.PersistToDisk = false;
    }

    // `vkCreatePipelineCache(VK_NULL_HANDLE, …)` is undefined behavior — some
    // loaders crash, others hang. Bail before touching Vulkan when the device
    // is null (test harness path; production never hits this).
    if (m_Device == VK_NULL_HANDLE)
    {
        return false;
    }

    // Create Vulkan pipeline cache
    VkPipelineCacheCreateInfo createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;

    // Seed from the persisted cache when a valid file exists. LoadCacheData makes the one read
    // of the file; a second read here could race a concurrent save of another engine process.
    // An in-memory cache starts empty: no file is read.
    std::optional<LoadedCache> loaded;
    if (m_Config.PersistToDisk)
        loaded = LoadCacheData();
    if (loaded)
    {
        createInfo.initialDataSize = loaded->Payload.size();
        createInfo.pInitialData = loaded->Payload.data();
        m_PersistedPayload = loaded->Identity;
    }

    VkResult result = vkCreatePipelineCache(m_Device, &createInfo, nullptr, &m_PipelineCache);
    if (result != VK_SUCCESS)
    {
        Logger::Log::Warning("PipelineCache: vkCreatePipelineCache failed: {}", static_cast<int>(result));
        return false;
    }

    m_Initialized = true;

    return true;
}

void VulkanPipelineCache::Shutdown(bool saveToDisk)
{
    if (!m_Initialized)
    {
        return;
    }

    // Save cache before shutdown (skipped during device rebuild — see header — and
    // for an in-memory cache, which owns no file).
    if (saveToDisk && m_Config.PersistToDisk)
        SaveCache();

    // Destroy Vulkan pipeline cache
    if (m_PipelineCache != VK_NULL_HANDLE)
    {
        vkDestroyPipelineCache(m_Device, m_PipelineCache, nullptr);
        m_PipelineCache = VK_NULL_HANDLE;
    }

    m_Initialized = false;
}

bool VulkanPipelineCache::SaveCache()
{
    if (m_PipelineCache == VK_NULL_HANDLE)
    {
        return false;
    }

    // Get cache data size
    size_t cacheSize = 0;
    VkResult result = vkGetPipelineCacheData(m_Device, m_PipelineCache, &cacheSize, nullptr);
    if (result != VK_SUCCESS || cacheSize == 0)
    {
        return false;
    }

    // Get cache data
    std::vector<uint8_t> cacheData(cacheSize);
    result = vkGetPipelineCacheData(m_Device, m_PipelineCache, &cacheSize, cacheData.data());
    if (result != VK_SUCCESS)
    {
        Logger::Log::Warning("PipelineCache: vkGetPipelineCacheData failed: {}", static_cast<int>(result));
        return false;
    }

    const PayloadIdentity current{cacheSize, Hashing::Fnv1a64(cacheData.data(), cacheSize)};
    if (m_PersistedPayload == current)
    {
        Logger::Log::Info("PipelineCache: {} bytes unchanged since the last read or write; the file is not rewritten",
                          cacheSize);
        m_Statistics.CacheSize = cacheSize;
        return true;
    }

    CacheHeader header;
    header.Version = m_Config.CacheVersion;
    header.PayloadSize = current.Size;
    header.PayloadHash = current.Hash;

    // Processes that share this folder save here at device teardown while others read at device start.
    // Write a per-process temporary file and rename it over the destination, so a reader never sees a
    // partial file.
    auto cachePath = GetCacheFilePath();
    {
        std::error_code ec;
        std::filesystem::create_directories(cachePath.parent_path(), ec);
        if (ec)
            Logger::Log::Warning("PipelineCache: create_directories failed: {} path={}", ec.message(), PathToUtf8(cachePath.parent_path()));
    }
    std::filesystem::path tempPath = cachePath;
    tempPath += "." + std::to_string(
#ifdef _WIN32
        static_cast<unsigned long>(GetCurrentProcessId())
#else
        static_cast<unsigned long>(getpid())
#endif
        ) + ".tmp";

    Logger::Log::Info("PipelineCache: Saving {} bytes to {}", cacheData.size(), PathToUtf8(cachePath));
    {
        std::ofstream file(tempPath, std::ios::binary | std::ios::trunc);
        if (!file.is_open())
        {
            Logger::Log::Warning("PipelineCache: failed to open temp cache file for writing: {}",
                                 PathToUtf8(tempPath));
            return false;
        }
        file.write(reinterpret_cast<const char*>(&header), sizeof(header));
        file.write(reinterpret_cast<const char*>(cacheData.data()), static_cast<std::streamsize>(cacheSize));
        if (!file)
        {
            file.close();
            std::error_code ec;
            std::filesystem::remove(tempPath, ec);
            Logger::Log::Warning("PipelineCache: failed writing temp cache file: {}", PathToUtf8(tempPath));
            return false;
        }
    }

    std::error_code renameEc;
    std::filesystem::rename(tempPath, cachePath, renameEc);
    if (renameEc)
    {
        std::error_code ec;
        std::filesystem::remove(tempPath, ec);
        Logger::Log::Warning("PipelineCache: atomic publish failed: {} ({} -> {})",
                             renameEc.message(), PathToUtf8(tempPath), PathToUtf8(cachePath));
        return false;
    }

    m_PersistedPayload = current;
    m_Statistics.CacheSize = cacheSize;
    return true;
}

bool VulkanPipelineCache::LoadCache()
{
    return LoadCacheData().has_value();
}

std::optional<VulkanPipelineCache::LoadedCache> VulkanPipelineCache::LoadCacheData()
{
    // A concurrent writer (another engine process saving on its device
    // teardown) or a torn file must degrade to a cold cache — never throw
    // and never hand unvalidated sizes to an allocation. try/catch is the
    // final backstop (e.g. bad_alloc); every expected inconsistency is
    // handled explicitly below.
    try
    {
        auto cachePath = GetCacheFilePath();
        std::ifstream file(cachePath, std::ios::binary);
        if (!file.is_open())
        {
            return std::nullopt;
        }

        CacheHeader header;
        file.read(reinterpret_cast<char*>(&header), sizeof(header));
        if (file.gcount() != sizeof(header))
        {
            return std::nullopt;
        }

        if (header.Magic != kCacheMagic || header.Version != m_Config.CacheVersion)
        {
            return std::nullopt;
        }
        if (header.PayloadSize == 0 || header.PayloadSize > m_Config.MaxCacheSize)
        {
            Logger::Log::Warning("PipelineCache: implausible payload size {} in {}; ignoring cache",
                                 header.PayloadSize, PathToUtf8(cachePath));
            return std::nullopt;
        }

        // The payload size comes from the file end and must match the header. tellg reports -1
        // on failure, and a truncated file can be shorter than the header.
        file.seekg(0, std::ios::end);
        const std::streamoff endPos = file.tellg();
        if (endPos < static_cast<std::streamoff>(sizeof(header)))
        {
            return std::nullopt;
        }
        const uint64_t payloadSize = static_cast<uint64_t>(endPos) - sizeof(header);
        if (payloadSize != header.PayloadSize)
        {
            return std::nullopt;
        }

        file.seekg(sizeof(header));
        LoadedCache loaded;
        loaded.Payload.resize(static_cast<size_t>(payloadSize));
        file.read(reinterpret_cast<char*>(loaded.Payload.data()), static_cast<std::streamsize>(payloadSize));
        if (file.gcount() != static_cast<std::streamsize>(payloadSize))
        {
            return std::nullopt;
        }
        file.close();

        loaded.Identity = {payloadSize, header.PayloadHash};
        if (m_Config.EnableValidation &&
            Hashing::Fnv1a64(loaded.Payload.data(), loaded.Payload.size()) != header.PayloadHash)
        {
            Logger::Log::Warning("PipelineCache: checksum mismatch in {}; ignoring cache", PathToUtf8(cachePath));
            return std::nullopt;
        }

        return loaded;
    }
    catch (const std::exception& e)
    {
        Logger::Log::Warning("PipelineCache: load failed ({}); starting cold", e.what());
        return std::nullopt;
    }
}

void VulkanPipelineCache::ClearCache()
{
    auto cachePath = GetCacheFilePath();
    if (std::filesystem::exists(cachePath))
    {
        std::filesystem::remove(cachePath);
    }
    m_PersistedPayload.reset();

    // Reset statistics
    m_Statistics = {};
}

void VulkanPipelineCache::RecordPipelineCreation(double creationTimeMs, bool wasCached)
{
    std::lock_guard<std::mutex> lock(m_StatisticsMutex);
    m_Statistics.TotalPipelines++;

    if (wasCached)
    {
        m_Statistics.CacheHits++;
        m_Statistics.AverageCachedCreationTime =
            (m_Statistics.AverageCachedCreationTime * (m_Statistics.CacheHits - 1) + creationTimeMs) / m_Statistics.CacheHits;
    }
    else
    {
        m_Statistics.CacheMisses++;
        m_Statistics.AverageCreationTime =
            (m_Statistics.AverageCreationTime * (m_Statistics.CacheMisses - 1) + creationTimeMs) / m_Statistics.CacheMisses;
    }
}

std::filesystem::path VulkanPipelineCache::GetCacheFilePath() const
{
    return m_Config.CacheDirectory / m_Config.CacheFileName;
}

bool VulkanPipelineCache::CreateCacheDirectory()
{
    try
    {
        std::filesystem::create_directories(m_Config.CacheDirectory);
        return true;
    }
    catch (const std::exception& e)
    {
        Logger::Log::Warning("PipelineCache: failed to create directory: {}", e.what());
        return false;
    }
}

// Pipeline Creation Timer Implementation
PipelineCreationTimer::PipelineCreationTimer(VulkanPipelineCache* cache, bool wasCached)
    : m_Cache(cache), m_WasCached(wasCached)
{
    m_StartTime = std::chrono::high_resolution_clock::now();
}

PipelineCreationTimer::~PipelineCreationTimer()
{
    if (m_Cache)
    {
        auto endTime = std::chrono::high_resolution_clock::now();
        auto duration = std::chrono::duration_cast<std::chrono::microseconds>(endTime - m_StartTime);
        double timeMs = duration.count() / 1000.0;
        m_Cache->RecordPipelineCreation(timeMs, m_WasCached);
    }
}

} // namespace Rendering
} // namespace GameEngine
