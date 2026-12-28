/**
 * @file VulkanPipelineCache.cpp
 * @brief Vulkan Pipeline Cache implementation
 */

#include "VulkanPipelineCache.h"
#include "Logger/Logger.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include <chrono>
#include <format>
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
    std::error_code folderError;
    if (m_Config.PersistToDisk)
        std::filesystem::create_directories(m_Config.CacheDirectory, folderError);
    if (folderError)
    {
        Logger::Log::Warning("PipelineCache: cannot create the cache folder {} ({}); the pipeline cache stays in "
                             "memory for this session. Make the folder writable.",
                             PathToUtf8(LoggedCacheFolder()), folderError.message());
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
    CacheRead read;
    if (m_Config.PersistToDisk)
    {
        read = LoadCacheData();
        LogCacheRead(read);
    }
    if (read.Cache)
    {
        createInfo.initialDataSize = read.Cache->Payload.size();
        createInfo.pInitialData = read.Cache->Payload.data();
        m_PersistedPayload = read.Cache->Identity;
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

    const Statistics statistics = GetStatistics();
    Logger::Log::Info("PipelineCache: {} pipelines created since the cache started, {} of them served by the cache "
                      "(the driver reports a hit for graphics pipelines on Vulkan 1.3 or later)",
                      statistics.TotalPipelines, statistics.CacheHits);

    // Save cache before shutdown (skipped during device rebuild — see header).
    if (saveToDisk)
        SaveCache();

    // Destroy Vulkan pipeline cache
    if (m_PipelineCache != VK_NULL_HANDLE)
    {
        vkDestroyPipelineCache(m_Device, m_PipelineCache, nullptr);
        m_PipelineCache = VK_NULL_HANDLE;
    }

    m_Initialized = false;
}

VulkanPipelineCache::DriverData
VulkanPipelineCache::ReadDriverData(FunctionRef<VkResult(size_t* size, void* data)> getData, uint64_t maxBytes)
{
    DriverData data;
    for (int read = 0; read < kMaxDataReads; ++read)
    {
        size_t size = 0;
        data.Result = getData(&size, nullptr);
        data.Size = size;
        if (data.Result != VK_SUCCESS || size == 0 || size > maxBytes)
        {
            data.Bytes.clear();
            return data;
        }
        data.Bytes.resize(size);
        data.Result = getData(&size, data.Bytes.data());
        if (data.Result == VK_SUCCESS)
        {
            data.Bytes.resize(size);
            data.Size = size;
            return data;
        }
        if (data.Result != VK_INCOMPLETE)
            break;
    }
    data.Bytes.clear();
    return data;
}

bool VulkanPipelineCache::SaveCache()
{
    if (m_PipelineCache == VK_NULL_HANDLE || !m_Config.PersistToDisk)
    {
        return false;
    }

    const DriverData driverData = ReadDriverData(
        [this](size_t* size, void* data) { return vkGetPipelineCacheData(m_Device, m_PipelineCache, size, data); },
        m_Config.MaxCacheSize);
    const std::vector<uint8_t>& cacheData = driverData.Bytes;
    const uint64_t cacheSize = driverData.Size;
    if (driverData.Result == VK_INCOMPLETE)
    {
        Logger::Log::Info("PipelineCache: new pipelines came during each of {} reads of the driver's data; {} stays as "
                          "it is until the next save",
                          kMaxDataReads, DescribeCacheFile());
        return false;
    }
    if (driverData.Result != VK_SUCCESS)
    {
        Logger::Log::Warning("PipelineCache: vkGetPipelineCacheData failed: {}", static_cast<int>(driverData.Result));
        return false;
    }
    if (cacheSize == 0)
    {
        return false;
    }

    // The load refuses a payload above the limit. The data holds every pipeline of the seed, so a
    // file kept from before would only grow again: the next start begins with an empty cache.
    if (!FitsTheLimit(cacheSize))
    {
        std::error_code ec;
        std::filesystem::remove(GetCacheFilePath(), ec);
        m_PersistedPayload.reset();
        Logger::Log::Warning("PipelineCache: {} bytes pass the limit of {} bytes; {} is removed, so the next start "
                             "builds its pipelines again and saves only the pipelines that it uses",
                             cacheSize, m_Config.MaxCacheSize, DescribeCacheFile());
        return false;
    }

    const PayloadIdentity current{cacheSize, Hashing::Fnv1a64(cacheData.data(), cacheSize)};
    if (m_PersistedPayload == current)
    {
        Logger::Log::Info("PipelineCache: {} bytes unchanged since the last read or write; the file is not rewritten",
                          cacheSize);
        std::lock_guard<std::mutex> lock(m_StatisticsMutex);
        m_Statistics.CacheSize = cacheSize;
        return true;
    }

    CacheHeader header;
    header.Version = m_Config.CacheVersion;
    header.PayloadSize = current.Size;
    header.PayloadHash = current.Hash;

    // Processes that share this folder save here while others read at device start.
    // Write a per-process temporary file and rename it over the destination, so a reader never sees a
    // partial file.
    auto cachePath = GetCacheFilePath();
    {
        std::error_code ec;
        std::filesystem::create_directories(cachePath.parent_path(), ec);
        if (ec)
            Logger::Log::Warning("PipelineCache: cannot create the cache folder {} ({})",
                                 PathToUtf8(LoggedCacheFolder()), ec.message());
    }
    std::filesystem::path tempPath = cachePath;
    tempPath += "." + std::to_string(
#ifdef _WIN32
        static_cast<unsigned long>(GetCurrentProcessId())
#else
        static_cast<unsigned long>(getpid())
#endif
        ) + ".tmp";

    Logger::Log::Info("PipelineCache: Saving {} bytes to {}", cacheData.size(), DescribeCacheFile());
    {
        std::ofstream file(tempPath, std::ios::binary | std::ios::trunc);
        if (!file.is_open())
        {
            Logger::Log::Warning("PipelineCache: cannot open a temporary file beside {} for writing",
                                 DescribeCacheFile());
            return false;
        }
        file.write(reinterpret_cast<const char*>(&header), sizeof(header));
        file.write(reinterpret_cast<const char*>(cacheData.data()), static_cast<std::streamsize>(cacheSize));
        if (!file)
        {
            file.close();
            std::error_code ec;
            std::filesystem::remove(tempPath, ec);
            Logger::Log::Warning("PipelineCache: cannot write the temporary file beside {}", DescribeCacheFile());
            return false;
        }
    }

    std::error_code renameEc;
    std::filesystem::rename(tempPath, cachePath, renameEc);
    if (renameEc)
    {
        std::error_code ec;
        std::filesystem::remove(tempPath, ec);
        Logger::Log::Warning("PipelineCache: cannot replace {} with the temporary file ({})", DescribeCacheFile(),
                             renameEc.message());
        return false;
    }

    m_PersistedPayload = current;
    std::lock_guard<std::mutex> lock(m_StatisticsMutex);
    m_Statistics.CacheSize = cacheSize;
    return true;
}

bool VulkanPipelineCache::LoadCache()
{
    return LoadCacheData().Cache.has_value();
}

VulkanPipelineCache::CacheRead VulkanPipelineCache::LoadCacheData()
{
    // A concurrent writer (another engine process that saves) or a torn
    // file must degrade to a cold cache — never throw and never hand
    // unvalidated sizes to an allocation. try/catch is the
    // final backstop (e.g. bad_alloc); every expected inconsistency is
    // handled explicitly below.
    try
    {
        std::ifstream file(GetCacheFilePath(), std::ios::binary);
        if (!file.is_open())
        {
            return {};
        }

        CacheHeader header;
        file.read(reinterpret_cast<char*>(&header), sizeof(header));
        if (file.gcount() != sizeof(header))
        {
            return {.Refusal = "the file is shorter than its header"};
        }

        if (header.Magic != kCacheMagic || header.Version != m_Config.CacheVersion)
        {
            return {.Refusal = "another file layout version"};
        }
        if (header.PayloadSize == 0 || !FitsTheLimit(header.PayloadSize))
        {
            return {.Refusal = "the payload size is zero or above the limit"};
        }

        // The payload size comes from the file end and must match the header. tellg reports -1
        // on failure, and a truncated file can be shorter than the header.
        file.seekg(0, std::ios::end);
        const std::streamoff endPos = file.tellg();
        if (endPos < static_cast<std::streamoff>(sizeof(header)))
        {
            return {.Refusal = "the file end cannot be read"};
        }
        const uint64_t payloadSize = static_cast<uint64_t>(endPos) - sizeof(header);
        if (payloadSize != header.PayloadSize)
        {
            return {.Refusal = "the file size differs from the size in its header"};
        }

        file.seekg(sizeof(header));
        LoadedCache loaded;
        loaded.Payload.resize(static_cast<size_t>(payloadSize));
        file.read(reinterpret_cast<char*>(loaded.Payload.data()), static_cast<std::streamsize>(payloadSize));
        if (file.gcount() != static_cast<std::streamsize>(payloadSize))
        {
            return {.Refusal = "the payload cannot be read"};
        }
        file.close();

        loaded.Identity = {payloadSize, header.PayloadHash};
        if (m_Config.EnableValidation &&
            Hashing::Fnv1a64(loaded.Payload.data(), loaded.Payload.size()) != header.PayloadHash)
        {
            return {.Refusal = "the checksum differs"};
        }
        // A driver may drop the data of another device or driver version without an error.
        if (const std::string_view refusal = DriverHeaderRefusal(loaded.Payload); !refusal.empty())
            return {.Refusal = std::string(refusal)};

        return {.Cache = std::move(loaded)};
    }
    catch (const std::exception& e)
    {
        return {.Refusal = std::format("the read failed: {}", e.what())};
    }
}

std::string_view VulkanPipelineCache::DriverHeaderRefusal(const std::vector<uint8_t>& payload) const
{
    if (!m_Config.DeviceProperties)
        return {};
    VkPipelineCacheHeaderVersionOne header{};
    if (payload.size() < sizeof(header))
        return "the driver header is cut short";
    std::memcpy(&header, payload.data(), sizeof(header));
    if (header.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || header.headerSize < sizeof(header))
        return "the driver header is not of version one";
    const VkPhysicalDeviceProperties& device = *m_Config.DeviceProperties;
    if (header.vendorID != device.vendorID)
        return "another GPU vendor wrote it: the vendor ID differs";
    if (header.deviceID != device.deviceID)
        return "another GPU wrote it: the device ID differs";
    if (std::memcmp(header.pipelineCacheUUID, device.pipelineCacheUUID, VK_UUID_SIZE) != 0)
        return "another driver version wrote it: the pipeline cache UUID differs";
    return {};
}

std::filesystem::path VulkanPipelineCache::LoggedCacheFolder() const
{
    // The folder above the cache folder names the game or the editor; the folders above it are the user's.
    std::filesystem::path directory = m_Config.CacheDirectory;
    if (!directory.has_filename())
        directory = directory.parent_path();
    return directory.parent_path().filename() / directory.filename();
}

std::string VulkanPipelineCache::DescribeCacheFile() const
{
    return PathToUtf8(LoggedCacheFolder() / m_Config.CacheFileName);
}

void VulkanPipelineCache::LogCacheRead(const CacheRead& read) const
{
    if (read.Cache)
        Logger::Log::Info("PipelineCache: {} holds {} bytes; the cache starts from them", DescribeCacheFile(),
                          read.Cache->Payload.size());
    else if (!read.Refusal.empty())
        Logger::Log::Info("PipelineCache: {} is not used ({}); the cache starts empty", DescribeCacheFile(),
                          read.Refusal);
    else
        Logger::Log::Info("PipelineCache: no file {}; the cache starts empty", DescribeCacheFile());
}

void VulkanPipelineCache::ClearCache()
{
    auto cachePath = GetCacheFilePath();
    if (std::filesystem::exists(cachePath))
    {
        std::filesystem::remove(cachePath);
    }
    m_PersistedPayload.reset();

    std::lock_guard<std::mutex> lock(m_StatisticsMutex);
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
