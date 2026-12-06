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
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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

std::vector<uint8_t> ReadFileBytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// An empty folder keeps the device's pipeline cache in memory.
std::unique_ptr<IDevice> CreateHeadlessDevice(const std::filesystem::path& pipelineCacheDirectory = {})
{
    DeviceDesc desc{};
    desc.preferredAPI = GraphicsAPI::Vulkan;
    desc.enableSwapchain = false;
    desc.enableDynamicRendering = true;
    desc.pipelineCacheDirectory = pipelineCacheDirectory;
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

// The other half: a file that passes the reader's checks but holds a cache that the driver
// does not accept (a driver header for no real device) is replaced at close.
TEST_F(VulkanPipelineCacheTest, ADeviceReplacesACacheThatTheDriverDoesNotAccept) {
    GameEngine::TestUtils::ScopedTempDir root(
        GameEngine::TestUtils::MakeUniqueTempDirectory("pipeline_cache_root"));
    const std::filesystem::path directory = root.Path() / "PipelineCache";
    const std::filesystem::path file = directory / "vulkan_pipeline_cache.bin";
    VkPipelineCacheHeaderVersionOne foreignHeader{};
    foreignHeader.headerSize = sizeof(foreignHeader);
    foreignHeader.headerVersion = VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
    std::vector<uint8_t> foreignPayload(sizeof(foreignHeader));
    std::memcpy(foreignPayload.data(), &foreignHeader, sizeof(foreignHeader));
    WriteCacheFile(file, foreignPayload, GameEngine::Hashing::Fnv1a64(foreignPayload.data(), foreignPayload.size()));
    const std::vector<uint8_t> planted = ReadFileBytes(file);

    ScopedLogCapture capture;
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
        if (!device)
            GTEST_SKIP() << "no Vulkan device";
    }
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache: checksum mismatch"), 0u)
        << "the reader refused the planted file, so the device did not seed from it";
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache: Saving"), 1u);
    EXPECT_NE(ReadFileBytes(file), planted);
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
    EXPECT_EQ(capture.CountLinesContaining("PipelineCache: checksum mismatch"), 1u)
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
    const std::string name = GameEngine::PathToUtf8(directory);

    ScopedLogCapture capture;
    {
        std::unique_ptr<IDevice> device = CreateHeadlessDevice(directory);
        if (!device)
            GTEST_SKIP() << "no Vulkan device";
    }
    EXPECT_EQ(capture.CountLinesContaining(("checksum mismatch in " + name).c_str()), 1u) << "the read did not log " << name;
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
