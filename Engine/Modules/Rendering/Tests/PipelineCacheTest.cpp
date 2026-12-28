/**
 * @file VulkanPipelineCacheTest.cpp
 * @brief Unit tests for Pipeline Cache functionality
 */

#include <gtest/gtest.h>
#include "VulkanPipelineCache/VulkanPipelineCache.h"
#include "VulkanDevice/VulkanDevice.h"
#include "Logger/LogSink.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "TestTempDir.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine::Rendering;

class VulkanPipelineCacheTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Create a mock Vulkan device (VK_NULL_HANDLE for testing)
        m_Device = VK_NULL_HANDLE;
        
        // Use a test-specific cache directory, relative to the working directory every test
        // process of this build shares; the process id keeps a concurrent run's cleanup out of it.
        m_Config.CacheDirectory = "test_cache_" + std::to_string(GameEngine::TestUtils::GetProcessIdForTests()) + "/";
        m_Config.CacheFileName = "test_pipeline_cache.bin";
        // The fixture is the file-backed cache; the in-memory test turns this off itself.
        m_Config.PersistToDisk = true;
        
        // Clean up any existing test cache
        CleanupTestCache();
    }

    void TearDown() override {
        CleanupTestCache();
    }

    void CleanupTestCache() {
        try {
            std::filesystem::remove_all(m_Config.CacheDirectory);
        } catch (...) {
            // Ignore cleanup errors
        }
    }

    VkDevice m_Device;
    VulkanPipelineCache::Config m_Config;
};

TEST_F(VulkanPipelineCacheTest, InitializationWithNullDevice) {
    // Test that pipeline cache handles null device gracefully
    VulkanPipelineCache cache(m_Device, m_Config);
    
    // Should not crash, but may not fully initialize without valid device
    // This tests the error handling paths
    bool result = cache.Initialize();
    
    // With null device, initialization should fail gracefully
    EXPECT_FALSE(result);
}

TEST_F(VulkanPipelineCacheTest, ConfigurationSettings) {
    VulkanPipelineCache::Config config;
    config.CacheDirectory = "custom_cache/";
    config.CacheFileName = "custom_cache.bin";
    config.EnableValidation = false;
    config.MaxCacheSize = 32 * 1024 * 1024; // 32MB

    VulkanPipelineCache cache(m_Device, config);
    
    // Verify configuration is stored correctly
    auto cachePath = cache.GetCacheFilePath();
    // `parent_path()` strips the trailing slash, so compare without it.
    EXPECT_EQ(cachePath.parent_path().string(), "custom_cache");
    EXPECT_EQ(cachePath.filename().string(), "custom_cache.bin");
}

TEST_F(VulkanPipelineCacheTest, CacheDirectoryCreation) {
    VulkanPipelineCache cache(m_Device, m_Config);
    
    // Initialize should create the cache directory
    cache.Initialize();
    
    // Verify directory was created
    EXPECT_TRUE(std::filesystem::exists(m_Config.CacheDirectory));
    EXPECT_TRUE(std::filesystem::is_directory(m_Config.CacheDirectory));
}

TEST_F(VulkanPipelineCacheTest, CacheFileOperations) {
    VulkanPipelineCache cache(m_Device, m_Config);
    cache.Initialize();
    
    // Test cache file path generation
    auto cachePath = cache.GetCacheFilePath();
    EXPECT_FALSE(cachePath.empty());
    EXPECT_EQ(cachePath.filename().string(), m_Config.CacheFileName);
    
    // Test cache clearing
    cache.ClearCache();
    EXPECT_FALSE(std::filesystem::exists(cachePath));
}

TEST_F(VulkanPipelineCacheTest, StatisticsTracking) {
    VulkanPipelineCache cache(m_Device, m_Config);
    cache.Initialize();
    
    // Test initial statistics
    auto stats = cache.GetStatistics();
    EXPECT_EQ(stats.TotalPipelines, 0u);
    EXPECT_EQ(stats.CacheHits, 0u);
    EXPECT_EQ(stats.CacheMisses, 0u);
    EXPECT_EQ(stats.CacheSize, 0u);

    // Test recording pipeline creation
    cache.RecordPipelineCreation(5.0, false); // Cache miss
    cache.RecordPipelineCreation(1.0, true);  // Cache hit

    stats = cache.GetStatistics();
    EXPECT_EQ(stats.TotalPipelines, 2u);
    EXPECT_EQ(stats.CacheHits, 1u);
    EXPECT_EQ(stats.CacheMisses, 1u);
    EXPECT_DOUBLE_EQ(stats.AverageCreationTime, 5.0);
    EXPECT_DOUBLE_EQ(stats.AverageCachedCreationTime, 1.0);
}

TEST_F(VulkanPipelineCacheTest, PipelineCreationTimer) {
    VulkanPipelineCache cache(m_Device, m_Config);
    cache.Initialize();
    
    // Test RAII timer
    {
        PipelineCreationTimer timer(&cache, false);
        // Simulate some work
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    
    auto stats = cache.GetStatistics();
    EXPECT_EQ(stats.TotalPipelines, 1u);
    EXPECT_EQ(stats.CacheMisses, 1u);
    EXPECT_GT(stats.AverageCreationTime, 0.0);
}

TEST_F(VulkanPipelineCacheTest, ValidityChecks) {
    VulkanPipelineCache cache(m_Device, m_Config);
    
    // Before initialization
    EXPECT_FALSE(cache.IsValid());
    
    // After initialization (may still be false with null device)
    cache.Initialize();
    // With null device, cache won't be valid, but this tests the API
}

TEST_F(VulkanPipelineCacheTest, MultipleInstances) {
    // Test that multiple cache instances can coexist
    VulkanPipelineCache::Config config1 = m_Config;
    config1.CacheFileName = "cache1.bin";

    VulkanPipelineCache::Config config2 = m_Config;
    config2.CacheFileName = "cache2.bin";
    
    VulkanPipelineCache cache1(m_Device, config1);
    VulkanPipelineCache cache2(m_Device, config2);
    
    cache1.Initialize();
    cache2.Initialize();
    
    // Both should have different cache files
    EXPECT_NE(cache1.GetCacheFilePath(), cache2.GetCacheFilePath());
}

// A cache configured for memory only touches no file system path at all: no directory,
// no read, no write. The null device stops Initialize before vkCreatePipelineCache,
// which is past the point where a directory would have been created.
TEST_F(VulkanPipelineCacheTest, AnInMemoryCacheCreatesNoDirectory) {
    m_Config.PersistToDisk = false;
    VulkanPipelineCache cache(m_Device, m_Config);
    cache.Initialize();
    EXPECT_FALSE(std::filesystem::exists(m_Config.CacheDirectory));
}

namespace
{
using LogLines = std::vector<std::string>;

// This binary links the Rendering module and its Logger objects directly, so the
// pipeline cache logs through the process's own logger state: a sink installed here
// sees its lines. Shared buffer because the logger owns the sink and the test
// outlives it.
class CapturingSink final : public Logger::LogSink
{
  public:
    explicit CapturingSink(std::shared_ptr<LogLines> lines) : m_Lines(std::move(lines)) {}

    void Write(const Logger::LogMessage& message) override
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Lines->push_back(message.Message);
    }
    void Flush() override {}
    bool ShouldLog(Logger::LogLevel) const override { return true; }
    std::string GetName() const override { return "PipelineCacheTestLogCapture"; }

  private:
    std::mutex m_Mutex;
    std::shared_ptr<LogLines> m_Lines;
};

// Replaces the sink set with a capture for the scope's lifetime (the binary installs
// none of its own), and restores an empty sink set on every exit path.
class ScopedLogCapture
{
  public:
    ScopedLogCapture() : m_Lines(std::make_shared<LogLines>())
    {
        Logger::Log::Config config;
        config.GlobalMinLevel = Logger::LogLevel::Info;
        Logger::Log::Initialize(config);
        Logger::Log::ClearSinks();
        Logger::Log::AddSink(std::make_unique<CapturingSink>(m_Lines));
    }
    ~ScopedLogCapture()
    {
        Logger::Log::Flush();
        Logger::Log::ClearSinks();
    }
    ScopedLogCapture(const ScopedLogCapture&) = delete;
    ScopedLogCapture& operator=(const ScopedLogCapture&) = delete;

    // Lines logged so far that contain `needle`; dispatch is asynchronous, so the
    // logger is flushed first.
    size_t CountLinesContaining(const char* needle) const
    {
        Logger::Log::Flush();
        size_t count = 0;
        for (const std::string& line : *m_Lines)
            if (line.find(needle) != std::string::npos)
                ++count;
        return count;
    }

  private:
    std::shared_ptr<LogLines> m_Lines;
};

// The cache file's layout, written by hand: magic, version, payload size, payload hash, payload.
struct CacheFileHeader
{
    uint32_t Magic = 0x56504C43;
    uint32_t Version = 2;
    uint64_t PayloadSize = 0;
    uint64_t PayloadHash = 0;
};

void WriteCacheFile(const std::filesystem::path& path, const std::vector<uint8_t>& payload, uint64_t payloadHash)
{
    std::filesystem::create_directories(path.parent_path());
    const CacheFileHeader header{.PayloadSize = payload.size(), .PayloadHash = payloadHash};
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(&header), sizeof(header));
    out.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
}

// A structurally valid file whose hash does not match the payload, so a reader that opens it
// logs the checksum warning and ignores it.
void WriteCacheFileWithBadChecksum(const std::filesystem::path& path)
{
    constexpr uint64_t kWrongHash = 0;
    WriteCacheFile(path, std::vector<uint8_t>(64, 'x'), kWrongHash);
}

// A file with a valid checksum whose payload is only the driver header `header`.
void WriteCacheFileWithDriverHeader(const std::filesystem::path& path, const VkPipelineCacheHeaderVersionOne& header)
{
    std::vector<uint8_t> payload(sizeof(header));
    std::memcpy(payload.data(), &header, sizeof(header));
    WriteCacheFile(path, payload, GameEngine::Hashing::Fnv1a64(payload.data(), payload.size()));
}

std::vector<uint8_t> ReadFileBytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Stands in for vkGetPipelineCacheData while other threads build: each size query is followed by one new byte of
// data, `Growths` times. A read into too little room gives what fits and VK_INCOMPLETE, as the driver does.
struct GrowingDriverData
{
    std::vector<uint8_t> Data;
    int Growths = 0;
    int Reads = 0;

    VkResult operator()(size_t* size, void* data)
    {
        if (!data)
        {
            *size = Data.size();
            if (Growths-- > 0)
                Data.push_back(static_cast<uint8_t>(Data.size()));
            return VK_SUCCESS;
        }
        ++Reads;
        const bool fits = *size >= Data.size();
        *size = std::min(*size, Data.size());
        std::memcpy(data, Data.data(), *size);
        return fits ? VK_SUCCESS : VK_INCOMPLETE;
    }
};

// Stands in for the engine's workers: keeps every job until the test runs it. A copy of the jobs outlives the device.
struct HeldJobs
{
    std::vector<std::function<void()>> Jobs;

    void Install(IDevice& device)
    {
        device.SetPipelineBuildDispatcher({.Dispatch = [this](std::function<void()> job, PipelineBuildPriority,
                                                              std::string_view) { Jobs.push_back(std::move(job)); }});
    }
    void RunAll()
    {
        for (const std::function<void()>& job : std::exchange(Jobs, {}))
            job();
    }
};

// A device whose requested save runs until the test lets it end, and then a little longer: a teardown that does
// not wait for the save passes it in that time.
class SlowSaveDevice : public VulkanDevice
{
  public:
    std::promise<void> SaveStarted;
    std::promise<void> SaveMayEnd;
    std::atomic<bool> SaveEnded = false;

  private:
    void SaveDiskPipelineCache() override
    {
        SaveStarted.set_value();
        SaveMayEnd.get_future().wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        SaveEnded = true;
    }
};

// An empty folder keeps the device's pipeline cache in memory.
DeviceDesc HeadlessDeviceDesc(const std::filesystem::path& pipelineCacheDirectory = {})
{
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableSwapchain = false;
    desc.enableDynamicRendering = true;
    desc.pipelineCacheDirectory = pipelineCacheDirectory;
    return desc;
}

std::unique_ptr<IDevice> CreateHeadlessDevice(const std::filesystem::path& pipelineCacheDirectory = {})
{
    const DeviceDesc desc = HeadlessDeviceDesc(pipelineCacheDirectory);
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        return nullptr;
    return device;
}
} // namespace

// A device persists its pipeline cache only when its DeviceDesc names a folder: a device with
// no folder saves nothing, and a device with a folder writes the file there at destruction.
// The second device also proves the capture sees the save line, so the first zero is a measurement.
TEST_F(VulkanPipelineCacheTest, ADeviceWritesItsCacheFileOnlyWhenItsDescriptionNamesAFolder) {
    GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("pipeline_cache_root"));
    const std::filesystem::path directory = root.Path() / "PipelineCache";
    const std::filesystem::path file = directory / "vulkan_pipeline_cache.bin";

    ScopedLogCapture capture;
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice();
        if (!device)
            GTEST_SKIP() << "no Vulkan device";
    }
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache: Saving"), 0u) << "a device with no folder saved its cache";

    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
        ASSERT_NE(device, nullptr);
    }
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache: Saving"), 1u);
    EXPECT_TRUE(std::filesystem::exists(file)) << file;
}

// A device that closes with the cache it loaded leaves the file alone: the second device
// seeds from the first one's file, compiles nothing, and logs that it skipped the write.
TEST_F(VulkanPipelineCacheTest, ADeviceDoesNotRewriteACacheThatDidNotChange) {
    GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("pipeline_cache_root"));
    const std::filesystem::path directory = root.Path() / "PipelineCache";
    const std::filesystem::path file = directory / "vulkan_pipeline_cache.bin";
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
        if (!device)
            GTEST_SKIP() << "no Vulkan device";
    }
    ASSERT_TRUE(std::filesystem::exists(file)) << file;
    const std::vector<uint8_t> firstWrite = ReadFileBytes(file);

    ScopedLogCapture capture;
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
        ASSERT_NE(device, nullptr);
    }
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache: Saving"), 0u)
        << "the second device rewrote a cache that did not change";
    EXPECT_EQ(capture.CountLinesContaining("unchanged since the last read or write"), 1u)
        << "the capture saw no skipped save, so the zero above proves nothing";
    EXPECT_EQ(ReadFileBytes(file), firstWrite);
}

// A save records what it wrote: a second save of the same cache object, here the one at
// device close, finds the data unchanged and does not write the file again.
TEST_F(VulkanPipelineCacheTest, ASecondSaveOfAnUnchangedCacheDoesNotWriteAgain) {
    GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("pipeline_cache_root"));
    const std::filesystem::path directory = root.Path() / "PipelineCache";
    const std::filesystem::path file = directory / "vulkan_pipeline_cache.bin";

    ScopedLogCapture capture;
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
        if (!device)
            GTEST_SKIP() << "no Vulkan device";
        VulkanPipelineCache* cache = static_cast<VulkanDevice&>(*device).GetVkDiskPipelineCache();
        ASSERT_NE(cache, nullptr);
        ASSERT_TRUE(cache->SaveCache());
    }
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache: Saving"), 1u)
        << "the save at device close wrote the data that the explicit save had written";
    EXPECT_EQ(capture.CountLinesContaining("unchanged since the last read or write"), 1u);
    EXPECT_TRUE(std::filesystem::exists(file)) << file;
}

// A pipeline that another thread builds between the size query and the read: the save asks again and gets all data.
TEST_F(VulkanPipelineCacheTest, AReadOfDataThatGrowsMeanwhileTakesAllOfIt) {
    GrowingDriverData driver{.Data = {1, 2, 3}, .Growths = 1};
    const VulkanPipelineCache::DriverData read = VulkanPipelineCache::ReadDriverData(driver, 1024);
    EXPECT_EQ(read.Result, VK_SUCCESS);
    EXPECT_EQ(read.Bytes, driver.Data) << "the read stopped at the data of the first size query";
    EXPECT_EQ(read.Size, driver.Data.size());
}

// Data that grows at every read, as while a scene builds: the save gives up and leaves the file as it is.
TEST_F(VulkanPipelineCacheTest, AReadOfDataThatNeverStopsGrowingEndsWithNoData) {
    GrowingDriverData driver{.Data = {1, 2, 3}, .Growths = 1000};
    const VulkanPipelineCache::DriverData read = VulkanPipelineCache::ReadDriverData(driver, 1024);
    EXPECT_EQ(read.Result, VK_INCOMPLETE);
    EXPECT_TRUE(read.Bytes.empty());
    EXPECT_EQ(driver.Reads, VulkanPipelineCache::kMaxDataReads);
}

// The save at the end of a load, on a worker: the file is there while the device lives, so a process that is
// killed keeps it. Requests that come while a save waits add no job, so no two saves write at once. A later
// request with no new pipeline writes nothing.
TEST_F(VulkanPipelineCacheTest, RequestedSavesRunOneAtATimeAndWriteOnlyNewData) {
    GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("pipeline_cache_root"));
    const std::filesystem::path directory = root.Path() / "PipelineCache";
    const std::filesystem::path file = directory / "vulkan_pipeline_cache.bin";
    HeldJobs held;
    std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    held.Install(*device);
    ScopedLogCapture capture;

    device->RequestDiskPipelineCacheSave();
    device->RequestDiskPipelineCacheSave();
    EXPECT_EQ(held.Jobs.size(), 1u);
    EXPECT_FALSE(std::filesystem::exists(file)) << "the calling thread wrote the file";
    held.RunAll();
    EXPECT_TRUE(std::filesystem::exists(file)) << file;
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache: Saving"), 1u);

    device->RequestDiskPipelineCacheSave();
    EXPECT_EQ(held.Jobs.size(), 1u) << "the save that ended still holds its row";
    held.RunAll();
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache: Saving"), 1u) << "a save with no new pipeline wrote the file";
    EXPECT_EQ(capture.CountLinesContaining("unchanged since the last read or write"), 1u);
}

// A device with no folder keeps its cache in memory: a requested save writes no file and no log line.
TEST_F(VulkanPipelineCacheTest, ARequestedSaveOfAnInMemoryCacheWritesNothing) {
    HeldJobs held;
    std::unique_ptr<IDevice> device = CreateHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    held.Install(*device);
    ScopedLogCapture capture;
    device->RequestDiskPipelineCacheSave();
    ASSERT_EQ(held.Jobs.size(), 1u);
    held.RunAll();
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache:"), 0u);
}

// A save that runs on a worker keeps its row: a second request adds no job, so no two saves write one file. The
// teardown waits for the save before it destroys anything that the save reads.
TEST_F(VulkanPipelineCacheTest, ARunningSaveHoldsOffASecondSaveAndTheTeardown) {
    HeldJobs held;
    SlowSaveDevice device;
    if (!device.Initialize(HeadlessDeviceDesc()))
        GTEST_SKIP() << "no Vulkan device";
    held.Install(device);
    bool endedBeforeTeardown = false;
    device.RegisterPerDeviceCacheCleanup("Test.SlowSave", [&](IDevice*) { endedBeforeTeardown = device.SaveEnded; });

    device.RequestDiskPipelineCacheSave();
    ASSERT_EQ(held.Jobs.size(), 1u);
    std::thread worker(std::exchange(held.Jobs, {}).front());
    device.SaveStarted.get_future().wait();
    device.RequestDiskPipelineCacheSave();
    EXPECT_TRUE(held.Jobs.empty()) << "a second save can write while the first one runs";

    device.SaveMayEnd.set_value();
    device.Shutdown();
    EXPECT_TRUE(endedBeforeTeardown) << "the teardown did not wait for the running save";
    worker.join();
}

// The worker comes to the save after the device is gone: the job finds its row cancelled and touches nothing.
TEST_F(VulkanPipelineCacheTest, ASaveThatRunsAfterItsDeviceIsGoneDoesNothing) {
    GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("pipeline_cache_root"));
    const std::filesystem::path directory = root.Path() / "PipelineCache";
    HeldJobs held;
    std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    held.Install(*device);
    device->RequestDiskPipelineCacheSave();
    ASSERT_EQ(held.Jobs.size(), 1u);
    device.reset();

    ScopedLogCapture capture;
    held.RunAll();
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache:"), 0u) << "the save of a device that is gone ran";
}

// A file with a valid checksum whose driver header names this GPU but another pipeline cache UUID, as
// after a driver update: the device does not seed from it, one line names the value that differs, and
// the save at close replaces the file.
TEST_F(VulkanPipelineCacheTest, ADeviceRefusesACacheFileOfAnotherDriverVersionAndReplacesIt) {
    GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("pipeline_cache_root"));
    const std::filesystem::path directory = root.Path() / "PipelineCache";
    const std::filesystem::path file = directory / "vulkan_pipeline_cache.bin";
    VkPhysicalDeviceProperties properties{};
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice();
        if (!device)
            GTEST_SKIP() << "no Vulkan device";
        vkGetPhysicalDeviceProperties(static_cast<VulkanDevice&>(*device).GetVkPhysicalDevice(), &properties);
    }
    VkPipelineCacheHeaderVersionOne foreignHeader{};
    foreignHeader.headerSize = sizeof(foreignHeader);
    foreignHeader.headerVersion = VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
    foreignHeader.vendorID = properties.vendorID;
    foreignHeader.deviceID = properties.deviceID;
    WriteCacheFileWithDriverHeader(file, foreignHeader);
    const std::vector<uint8_t> planted = ReadFileBytes(file);

    ScopedLogCapture capture;
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
        ASSERT_NE(device, nullptr);
    }
    EXPECT_EQ(capture.CountLinesContaining(
                  "is not used (another driver version wrote it: the pipeline cache UUID differs)"),
              1u);
    EXPECT_EQ(capture.CountLinesContaining("the cache starts from them"), 0u);
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache: Saving"), 1u);
    EXPECT_NE(ReadFileBytes(file), planted);
}

// Three files with a valid checksum whose driver header copies this device's header and changes one
// value: the vendor ID, the device ID or the pipeline cache UUID. For each file the device does not
// seed from it, one line names the value that differs, and the save at close replaces the file.
TEST_F(VulkanPipelineCacheTest, ADeviceRefusesACacheFileWhoseDriverHeaderDiffersInOneValueAndReplacesIt) {
    GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("pipeline_cache_root"));
    const std::filesystem::path directory = root.Path() / "PipelineCache";
    const std::filesystem::path file = directory / "vulkan_pipeline_cache.bin";
    VkPhysicalDeviceProperties properties{};
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice();
        if (!device)
            GTEST_SKIP() << "no Vulkan device";
        vkGetPhysicalDeviceProperties(static_cast<VulkanDevice&>(*device).GetVkPhysicalDevice(), &properties);
    }
    VkPipelineCacheHeaderVersionOne ownHeader{};
    ownHeader.headerSize = sizeof(ownHeader);
    ownHeader.headerVersion = VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
    ownHeader.vendorID = properties.vendorID;
    ownHeader.deviceID = properties.deviceID;
    std::memcpy(ownHeader.pipelineCacheUUID, properties.pipelineCacheUUID, VK_UUID_SIZE);

    struct ForeignFile
    {
        VkPipelineCacheHeaderVersionOne Header;
        const char* RefusalLine;
    };
    ForeignFile otherVendor{ownHeader, "is not used (another GPU vendor wrote it: the vendor ID differs)"};
    otherVendor.Header.vendorID += 1;
    ForeignFile otherDevice{ownHeader, "is not used (another GPU wrote it: the device ID differs)"};
    otherDevice.Header.deviceID += 1;
    ForeignFile otherDriver{ownHeader,
                            "is not used (another driver version wrote it: the pipeline cache UUID differs)"};
    otherDriver.Header.pipelineCacheUUID[0] ^= 0xFF;

    for (const ForeignFile& foreign : {otherVendor, otherDevice, otherDriver})
    {
        SCOPED_TRACE(foreign.RefusalLine);
        WriteCacheFileWithDriverHeader(file, foreign.Header);
        const std::vector<uint8_t> planted = ReadFileBytes(file);

        ScopedLogCapture capture;
        {
            std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
            ASSERT_NE(device, nullptr);
        }
        EXPECT_EQ(capture.CountLinesContaining(foreign.RefusalLine), 1u);
        EXPECT_EQ(capture.CountLinesContaining("the cache starts from them"), 0u);
        EXPECT_EQ(capture.CountLinesContaining("PipelineCache: Saving"), 1u);
        EXPECT_NE(ReadFileBytes(file), planted);
    }
}

// A device whose description names a cache folder reads and writes its cache there: an editor
// session with its own cache root keeps the pipeline cache in that root. A file with a bad
// checksum in the named folder shows the read.
TEST_F(VulkanPipelineCacheTest, ADeviceKeepsItsCacheInTheFolderItsDescriptionNames) {
    GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("pipeline_cache_root"));
    const std::filesystem::path directory = root.Path() / "session" / "PipelineCache";
    const std::filesystem::path file = directory / "vulkan_pipeline_cache.bin";
    WriteCacheFileWithBadChecksum(file);
    const std::vector<uint8_t> planted = ReadFileBytes(file);

    ScopedLogCapture capture;
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
        if (!device)
            GTEST_SKIP() << "no Vulkan device";
    }
    EXPECT_EQ(capture.CountLinesContaining("session/PipelineCache/vulkan_pipeline_cache.bin is not used (the checksum "
                                           "differs)"),
              1u)
        << "the device did not read the cache file in " << directory;
    EXPECT_NE(ReadFileBytes(file), planted) << "the device did not write its cache to " << directory;
}

// A cache folder whose name is outside ASCII and outside the Windows code pages of Western
// languages: the read and the save log the folder by its UTF-8 name, and nothing throws.
TEST_F(VulkanPipelineCacheTest, ADeviceLogsACacheFolderNameOutsideAscii) {
    GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("pipeline_cache_unicode"));
    const std::filesystem::path directory = root.Path() / std::filesystem::path(u8"キャッシュ");
    WriteCacheFileWithBadChecksum(directory / "vulkan_pipeline_cache.bin");
    const std::string name =
        GameEngine::PathToUtf8(root.Path().filename() / directory.filename() / "vulkan_pipeline_cache.bin");

    ScopedLogCapture capture;
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
        if (!device)
            GTEST_SKIP() << "no Vulkan device";
    }
    EXPECT_EQ(capture.CountLinesContaining((name + " is not used (the checksum differs)").c_str()), 1u)
        << "the read did not log " << name;
    EXPECT_EQ(capture.CountLinesContaining(("bytes to " + name).c_str()), 1u) << "the save did not log " << name;
}

// A cache folder that cannot be created (here a path under a file) keeps the cache in memory:
// the device still starts, and one warning names the folder and the fix.
TEST_F(VulkanPipelineCacheTest, ADeviceStartsWhenItsCacheFolderCannotBeCreated) {
    GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("pipeline_cache_blocked"));
    if (!CreateHeadlessDevice())
        GTEST_SKIP() << "no Vulkan device";
    const std::filesystem::path blocker = root.Path() / "file";
    std::ofstream(blocker) << "not a folder";

    ScopedLogCapture capture;
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(blocker / "PipelineCache");
        EXPECT_NE(device, nullptr) << "a cache folder that cannot be created stopped the device";
    }
    EXPECT_EQ(capture.CountLinesContaining("the pipeline cache stays in memory"), 1u);
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache: Saving"), 0u) << "the device tried to save at teardown";
    EXPECT_EQ(capture.CountLinesContaining("create_directories failed"), 0u);
    EXPECT_EQ(capture.CountLinesContaining("failed to create directory"), 0u) << "the folder logged a second warning";
}

// A device logs what its cache file gave at the start, with the cache folder and the folder above it
// and none of the user's folders above those, and at the end how many pipelines it created.
TEST_F(VulkanPipelineCacheTest, ADeviceLogsWhatItsCacheFileGaveAndWhatItCreated) {
    GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("pipeline_cache_root"));
    const std::filesystem::path directory = root.Path() / "Some Game" / "PipelineCache";
    const std::filesystem::path file = directory / "vulkan_pipeline_cache.bin";
    const char* const kName = "Some Game/PipelineCache/vulkan_pipeline_cache.bin";

    ScopedLogCapture capture;
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
        if (!device)
            GTEST_SKIP() << "no Vulkan device";
    }
    EXPECT_EQ(capture.CountLinesContaining((std::string("PipelineCache: no file ") + kName).c_str()), 1u);
    EXPECT_EQ(capture.CountLinesContaining("pipelines created since the cache started"), 1u);
    const uintmax_t saved = std::filesystem::file_size(file) - sizeof(CacheFileHeader);
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
        ASSERT_NE(device, nullptr);
    }
    EXPECT_EQ(capture.CountLinesContaining((std::string("PipelineCache: ") + kName + " holds " +
                                            std::to_string(saved) + " bytes").c_str()),
              1u);
    WriteCacheFileWithBadChecksum(file);
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
        ASSERT_NE(device, nullptr);
    }
    EXPECT_EQ(capture.CountLinesContaining((std::string(kName) + " is not used (the checksum differs)").c_str()), 1u);
    EXPECT_EQ(capture.CountLinesContaining(GameEngine::PathToUtf8(root.Path()).c_str()), 0u)
        << "a cache line names the user's folders";
}

// A file of 65 MiB, below the one limit of the save and the load, seeds the cache.
TEST_F(VulkanPipelineCacheTest, ALargeCacheFileLoadsAgain) {
    std::vector<uint8_t> payload(65ull * 1024 * 1024, 'x');
    WriteCacheFile(m_Config.CacheDirectory / m_Config.CacheFileName, payload,
                   GameEngine::Hashing::Fnv1a64(payload.data(), payload.size()));
    VulkanPipelineCache cache(m_Device, m_Config);
    EXPECT_TRUE(cache.LoadCache());
}

// A save whose data passes the limit removes the file: it never leaves a file that the next load
// refuses. The limit here is below the size of any driver data.
TEST_F(VulkanPipelineCacheTest, ASaveAboveTheLimitLeavesNoFileThatTheLoadRefuses) {
    std::unique_ptr<IDevice> device = CreateHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    m_Config.MaxCacheSize = 16;
    const std::filesystem::path file = m_Config.CacheDirectory / m_Config.CacheFileName;
    VulkanPipelineCache cache(static_cast<VulkanDevice&>(*device).GetVkDevice(), m_Config);
    ASSERT_TRUE(cache.Initialize());
    const std::vector<uint8_t> planted(8, 'x');
    WriteCacheFile(file, planted, GameEngine::Hashing::Fnv1a64(planted.data(), planted.size()));
    ASSERT_TRUE(cache.LoadCache()) << "the planted file is not a file that the load accepts";

    cache.SaveCache();
    EXPECT_FALSE(std::filesystem::exists(file)) << "the save left a file; the load accepts it: " << cache.LoadCache();
    cache.Shutdown(/*saveToDisk=*/false);
}

// Driver data of exactly the limit: the save writes it, and the load accepts the file.
TEST_F(VulkanPipelineCacheTest, ACacheOfExactlyTheLimitIsSavedAndLoaded) {
    std::unique_ptr<IDevice> device = CreateHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no Vulkan device";
    const VkDevice vkDevice = static_cast<VulkanDevice&>(*device).GetVkDevice();
    size_t emptyCacheBytes = 0;
    {
        VulkanPipelineCache probe(vkDevice, m_Config);
        ASSERT_TRUE(probe.Initialize());
        ASSERT_EQ(vkGetPipelineCacheData(vkDevice, probe.GetVkPipelineCache(), &emptyCacheBytes, nullptr), VK_SUCCESS);
        probe.Shutdown(/*saveToDisk=*/false);
    }
    m_Config.MaxCacheSize = emptyCacheBytes;
    VulkanPipelineCache cache(vkDevice, m_Config);
    ASSERT_TRUE(cache.Initialize());
    EXPECT_TRUE(cache.SaveCache()) << "the save refused " << emptyCacheBytes << " bytes at a limit of as many";
    EXPECT_TRUE(cache.LoadCache()) << "the load refused the file that the save wrote";
    cache.Shutdown(/*saveToDisk=*/false);
}

// Performance test for cache operations
TEST_F(VulkanPipelineCacheTest, CachePerformance) {
    VulkanPipelineCache cache(m_Device, m_Config);
    cache.Initialize();
    
    // Measure statistics update performance
    auto start = std::chrono::high_resolution_clock::now();
    
    for (int i = 0; i < 1000; ++i) {
        cache.RecordPipelineCreation(1.0, i % 2 == 0);
    }
    
    auto end = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::microseconds>(end - start);
    
    // Statistics updates should be very fast (< 1ms for 1000 operations)
    EXPECT_LT(duration.count(), 1000);
    
    auto stats = cache.GetStatistics();
    EXPECT_EQ(stats.TotalPipelines, 1000u);
    EXPECT_EQ(stats.CacheHits, 500u);
    EXPECT_EQ(stats.CacheMisses, 500u);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
