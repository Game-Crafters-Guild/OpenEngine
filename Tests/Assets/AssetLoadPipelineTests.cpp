#include "AssetCore/AssetRegistry.h"
#include "Assets/AssetDecodeCancellation.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetTasks.h"
#include "Assets/BinaryAsset.h"
#include "Assets/ParserRegistry.h"
#include "Core/EngineLoggerBridge.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Memory/FrameJoinedScope.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "../Jobs/HeldWorkers.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <initializer_list>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <vector>
#include <gtest/gtest.h>

using namespace GameEngine;

// A decode on the thread that holds a gate cannot be released by that thread: it fails after this deadline.
constexpr auto kHeldDecodeTimeout = std::chrono::seconds(20);

// End-to-end coverage of the asset load pipeline: blocking read on the
// AssetIOService, one merged processing+registration job on the JobSystem at
// JobPriority::Background (Awaited for a load something waits on), completion through the per-GUID shared promise.
class AssetLoadPipelineTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Create test directory
        testDir = TestUtils::MakeUniqueTempDirectory("asset_load_pipeline_test");
        std::filesystem::create_directories(testDir);

        // Files land before Initialize, so the startup scan claims an identity
        // for every one of them.
        writeTestAssetFiles();

        // Initialize job system with multiple threads for performance testing
        jobSystem = std::make_unique<JobSystem::WorkStealingThreadPool>(8);
        readQueue = std::make_unique<FileSystem::FileReadQueue>(*jobSystem);

        // Initialize asset manager
        assetManager = std::make_unique<AssetManager>();
        assetManager->Initialize(testDir, readQueue.get());

        // The startup scan is the other registrar for every file written above.
        // Drain it before any test registers or loads, so registration order is
        // the test's rather than a race (AssetDbHardening's path-collision
        // fixture arranges its registry the same way).
        assetManager->WaitForStartupScan();

        for (const auto& [filename, content, type] : testAssets) {
            testMetadata.push_back(
                MakeMetadata(assetManager->GetRegistry(), testDir / filename, content, type));
        }

        Logger::Log::Info("AssetLoadPipelineTest: Setup complete with {} test assets", testAssets.size());
    }

    void TearDown() override {
        // Cleanup
        if (assetManager) {
            assetManager->Shutdown();
            assetManager.reset();
        }
        readQueue.reset();

        if (jobSystem) {
            jobSystem->Shutdown();
            jobSystem.reset();
        }

        // Remove test directory
        std::filesystem::remove_all(testDir);

        Logger::Log::Info("AssetLoadPipelineTest: Teardown complete");
    }

    void writeTestAssetFiles() {
        // Create minimal valid WAV file (44 bytes header + 4 bytes data)
        std::string validWavData;
        validWavData += "RIFF";                    // ChunkID
        validWavData += "\x28\x00\x00\x00";       // ChunkSize (40 bytes, little-endian)
        validWavData += "WAVE";                    // Format
        validWavData += "fmt ";                    // Subchunk1ID
        validWavData += "\x10\x00\x00\x00";       // Subchunk1Size (16, little-endian)
        validWavData += "\x01\x00";               // AudioFormat (1 = PCM, little-endian)
        validWavData += "\x01\x00";               // NumChannels (1, little-endian)
        validWavData += "\x44\xAC\x00\x00";       // SampleRate (44100, little-endian)
        validWavData += "\x88\x58\x01\x00";       // ByteRate (88200, little-endian)
        validWavData += "\x02\x00";               // BlockAlign (2, little-endian)
        validWavData += "\x10\x00";               // BitsPerSample (16, little-endian)
        validWavData += "data";                    // Subchunk2ID
        validWavData += "\x04\x00\x00\x00";       // Subchunk2Size (4 bytes, little-endian)
        validWavData += "\x00\x00\x00\x00";       // Sample data (silence)

        // Create minimal valid OBJ file
        std::string validObjData =
            "# Test OBJ file\n"
            "v 0.0 0.0 0.0\n"
            "v 1.0 0.0 0.0\n"
            "v 0.0 1.0 0.0\n"
            "f 1 2 3\n";

        // Create various test assets for comprehensive testing
        testAssets = {
            {"small_texture.png", PngData(), AssetType::Texture},
            {"large_model.obj", validObjData, AssetType::Model},
            {"audio_clip.wav", validWavData, AssetType::Audio},
            {"ui_layout.xml",
             "<?xml version=\"1.0\"?>\n<UI id=\"root\"><Button id=\"b\" text=\"Test\"/></UI>\n",
             AssetType::UILayout},
            {"ui_style.css", "button { color: red; }", AssetType::UIStyle},
            {"generic_data.bin", std::string(1024 * 10, 'G'), AssetType::Unknown} // 10KB generic
        };

        for (const auto& [filename, content, type] : testAssets) {
            std::ofstream file(testDir / filename, std::ios::binary);
            file << content;
            file.close();
        }
    }

    static std::string PngData() {
        // Minimal valid 1x1 RGBA PNG (so TextureAsset can actually parse it).
        static const unsigned char kPng1x1Rgba[] = {
            0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
            0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
            0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
            0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4, 0x89,
            0x00, 0x00, 0x00, 0x0A, 0x49, 0x44, 0x41, 0x54,
            0x78, 0x9C, 0x63, 0x00, 0x01, 0x00, 0x00, 0x05, 0x00, 0x01,
            0x0D, 0x0A, 0x2D, 0xB4,
            0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44,
            0xAE, 0x42, 0x60, 0x82
        };
        return std::string(reinterpret_cast<const char*>(kPng1x1Rgba), sizeof(kPng1x1Rgba));
    }

    // Identity for an on-disk path belongs to the registry, never to the caller.
    // The project source is derived-identity, so GetOrCreateAssetGUID is a pure
    // function of the path and every registrar — this fixture, the startup scan,
    // the file watcher — converges on the same GUID. A caller-minted GUID is not
    // arbitrated (ClaimPathGuidLocked covers only the registry's own mint sites),
    // so whichever registrar commits last evicts the other's row by path and the
    // load then resolves nullptr.
    static AssetMetadata MakeMetadata(AssetRegistry& registry,
                                      const std::filesystem::path& assetPath,
                                      const std::string& content, AssetType type) {
        AssetMetadata metadata;
        metadata.Guid = registry.GetOrCreateAssetGUID(assetPath);
        metadata.Path = assetPath;
        metadata.Name = assetPath.stem().string();
        metadata.Extension = assetPath.extension().string();
        metadata.Type = type;
        metadata.FileSize = content.size();
        metadata.LastModified = std::filesystem::last_write_time(assetPath);
        return metadata;
    }

    // Creates <count> copies of the 1x1 PNG on disk and registers their
    // metadata; returns the registered metadata.
    std::vector<AssetMetadata> CreatePngFleet(size_t count, const std::string& prefix) {
        const std::string content = PngData();
        std::vector<AssetMetadata> fleet;
        fleet.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            const auto path = testDir / (prefix + std::to_string(i) + ".png");
            std::ofstream file(path, std::ios::binary);
            file << content;
            file.close();

            AssetMetadata metadata =
                MakeMetadata(assetManager->GetRegistry(), path, content, AssetType::Texture);
            assetManager->GetRegistry().RegisterAssetMetadata(metadata);
            fleet.push_back(std::move(metadata));
        }
        return fleet;
    }

    // Registers <count> PNG-typed metadata entries whose files never exist:
    // each read burns the full open-retry window (~50ms) on the read queue,
    // making them deterministic slow reads for saturating the read queue.
    std::vector<AssetMetadata> RegisterMissingAssets(size_t count, const std::string& prefix) {
        std::vector<AssetMetadata> gates;
        gates.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            AssetMetadata metadata;
            metadata.Path = testDir / (prefix + std::to_string(i) + ".png");
            metadata.Guid = assetManager->GetRegistry().GetOrCreateAssetGUID(metadata.Path);
            metadata.Name = metadata.Path.OnDisk().stem().string();
            metadata.Extension = ".png";
            metadata.Type = AssetType::Texture;
            metadata.FileSize = 64;
            assetManager->GetRegistry().RegisterAssetMetadata(metadata);
            gates.push_back(std::move(metadata));
        }
        return gates;
    }

    // Loads `path` through the path-and-callback request: whether it delivered an asset, or
    // nothing when the load did not complete within ten seconds.
    std::optional<bool> LoadByPath(const std::filesystem::path& path) {
        auto delivered = std::make_shared<std::promise<bool>>();
        auto outcome = delivered->get_future();
        assetManager->LoadAsset(path, [delivered](Result<SharedPtr<Asset>, AssetError> result) {
            delivered->set_value(result.IsOk() && result.Value());
        });
        if (outcome.wait_for(std::chrono::seconds(10)) != std::future_status::ready)
            return std::nullopt;
        return outcome.get();
    }

    // What the decode job's catch logs for a decode that threw.
    static constexpr std::string_view kDecodeThrewLine = "AssetDecodeJob: processing failed for";

    // The Error lines logged from creation on. The logger owns its sink for the rest of the
    // process, so the sink shares the lines it collects.
    struct ErrorLines {
        std::mutex Mutex;
        std::vector<std::string> Lines;

        bool AnyContains(std::string_view text) {
            Logger::Log::Flush();
            std::lock_guard lock(Mutex);
            return std::any_of(Lines.begin(), Lines.end(),
                               [text](const std::string& line) { return line.find(text) != std::string::npos; });
        }
    };

    static std::shared_ptr<ErrorLines> CaptureErrorLines() {
        auto errors = std::make_shared<ErrorLines>();
        // Engine is a SHARED library: the loaders log through Engine's Logger state.
        Logger::Log::RedirectToSharedState(GameEngine::GetEngineLoggerState());
        Logger::Log::Initialize({});
        auto sink = std::make_unique<Logger::CallbackSink>();
        sink->RegisterCallback([errors](const Logger::LogMessage& message) {
            if (message.Level != Logger::LogLevel::Error)
                return;
            std::lock_guard lock(errors->Mutex);
            errors->Lines.emplace_back(message.Message);
        });
        Logger::Log::AddSink(std::move(sink));
        return errors;
    }

    std::filesystem::path testDir;
    std::vector<std::tuple<std::string, std::string, AssetType>> testAssets;
    std::vector<AssetMetadata> testMetadata;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> jobSystem;
    std::unique_ptr<FileSystem::FileReadQueue> readQueue;
    std::unique_ptr<AssetManager> assetManager;
};

TEST_F(AssetLoadPipelineTest, SingleAssetCompletePipeline) {
    // Test the complete read -> decode pipeline for a single asset
    const auto& metadata = testMetadata[0]; // Use first test asset

    // Register the asset metadata with the registry first
    assetManager->GetRegistry().RegisterAssetMetadata(metadata);

    auto future = assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::Normal);
    ASSERT_EQ(future.wait_for(std::chrono::milliseconds(10000)), std::future_status::ready)
        << "load did not complete within timeout";

    SharedPtr<Asset> asset = future.get();
    ASSERT_NE(asset, nullptr);
    EXPECT_EQ(asset->GetGUID(), metadata.Guid);
    EXPECT_TRUE(assetManager->IsAssetLoaded(metadata.Guid));
}

// A load request for an asset whose file is missing completes, delivers no asset and leaves
// nothing loaded (the request path: LoadAsset(AssetLoadRequest) and its handle).
TEST_F(AssetLoadPipelineTest, AMissingFileFailsItsLoad) {
    const auto missing = RegisterMissingAssets(1, "missing_");

    AssetLoadRequest request;
    request.AssetGuid = missing[0].Guid;
    request.Priority = AssetLoadPriority::High;
    AssetLoadHandle handle = assetManager->LoadAsset(request);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!handle.IsComplete() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_TRUE(handle.IsComplete()) << "the load of a missing file did not complete";
    EXPECT_EQ(handle.GetResult(), nullptr) << "a missing file delivered an asset";
    EXPECT_FALSE(assetManager->IsAssetLoaded(missing[0].Guid));
}

// A .gltf whose buffer file is not beside it fails its own load with the loader's reason
// logged, and the next load runs.
TEST_F(AssetLoadPipelineTest, AGltfWithoutItsBufferFileFailsItsLoadAndTheNextLoadRuns) {
    const std::string gltf = R"({
      "asset": { "version": "2.0" },
      "scenes": [ { "nodes": [ 0 ] } ],
      "nodes": [ { "mesh": 0 } ],
      "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 } } ] } ],
      "buffers": [ { "byteLength": 36, "uri": "triangle.bin" } ],
      "bufferViews": [ { "buffer": 0, "byteLength": 36 } ],
      "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                       "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] } ]
    })";
    std::ofstream(testDir / "triangle.gltf", std::ios::binary) << gltf;

    const auto errors = CaptureErrorLines();
    EXPECT_EQ(LoadByPath(testDir / "triangle.gltf"), std::optional<bool>(false))
        << "a .gltf without its buffer file did not fail its load";

    EXPECT_TRUE(errors->AnyContains("triangle.gltf' is not loaded: its buffers do not load (cgltf_load_buffers: "
                                    "file_not_found)"))
        << "the loader's reason was not logged";
    // The decode job's catch logs this line only when the decode threw, which aborts the web module.
    EXPECT_FALSE(errors->AnyContains(kDecodeThrewLine)) << "the decode threw instead of returning no asset";

    EXPECT_EQ(LoadByPath(testDir / "large_model.obj"), std::optional<bool>(true))
        << "the load after the failed .gltf did not load";
}

// A .gltf whose buffer file is shorter than its byteLength fails its load as too short, not as absent.
TEST_F(AssetLoadPipelineTest, AGltfWhoseBufferFileIsShortFailsItsLoadAsTooShort) {
    std::ofstream(testDir / "short.gltf", std::ios::binary) << R"({
      "asset": { "version": "2.0" },
      "scenes": [ { "nodes": [ 0 ] } ],
      "nodes": [ { "mesh": 0 } ],
      "meshes": [ { "primitives": [ { "attributes": { "POSITION": 0 } } ] } ],
      "buffers": [ { "byteLength": 36, "uri": "short.bin" } ],
      "bufferViews": [ { "buffer": 0, "byteLength": 36 } ],
      "accessors": [ { "bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3",
                       "min": [ 0, 0, 0 ], "max": [ 1, 1, 0 ] } ]
    })";
    std::ofstream(testDir / "short.bin", std::ios::binary) << std::string(12, '\0');

    const auto errors = CaptureErrorLines();
    EXPECT_EQ(LoadByPath(testDir / "short.gltf"), std::optional<bool>(false))
        << "a .gltf with a short buffer file did not fail its load";
    EXPECT_TRUE(errors->AnyContains("short.gltf' is not loaded: its buffers do not load (cgltf_load_buffers: "
                                    "data_too_short)"))
        << "the load did not say that the buffer file is too short";
}

// An audio file that does not decode fails its own load, and the next load runs.
TEST_F(AssetLoadPipelineTest, AnAudioFileThatDoesNotDecodeFailsItsLoadAndTheNextLoadRuns) {
    // A RIFF/WAVE header with no fmt chunk.
    std::ofstream(testDir / "corrupt.wav", std::ios::binary) << std::string("RIFF\xff\xff\xff\xff" "WAVE", 12);

    const auto errors = CaptureErrorLines();
    EXPECT_EQ(LoadByPath(testDir / "corrupt.wav"), std::optional<bool>(false))
        << "an audio file that does not decode did not fail its load";
    // The decode job's catch logs this line only when the decode threw, which aborts the web module.
    EXPECT_FALSE(errors->AnyContains(kDecodeThrewLine)) << "the decode threw instead of returning no asset";

    EXPECT_EQ(LoadByPath(testDir / "large_model.obj"), std::optional<bool>(true))
        << "the load after the failed audio file did not load";
}

TEST_F(AssetLoadPipelineTest, MultipleAssetsParallelPipeline) {
    // Test parallel processing of multiple assets

    // Register all asset metadata with the registry first
    for (const auto& metadata : testMetadata) {
        assetManager->GetRegistry().RegisterAssetMetadata(metadata);
    }

    // Load all assets in parallel
    std::vector<AssetFuture> futures;
    futures.reserve(testMetadata.size());
    for (const auto& metadata : testMetadata) {
        futures.push_back(assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::Normal));
    }

    // Wait for all to complete
    bool allCompleted = true;
    for (auto& future : futures) {
        if (future.wait_for(std::chrono::milliseconds(15000)) != std::future_status::ready) {
            allCompleted = false;
        }
    }

    // Verify all pipelines completed
    EXPECT_TRUE(allCompleted);

    // Count successful assets. A load that completes may still produce no
    // usable result (e.g., an asset type whose support isn't wired up in this
    // standalone AssetManager harness). Those are acceptable here — the
    // contract this test enforces is "at least 3 of the 6 test assets load
    // end-to-end".
    int successfulAssets = 0;
    for (size_t i = 0; i < futures.size(); ++i) {
        SharedPtr<Asset> asset = futures[i].get();
        if (!asset) {
            Logger::Log::Info("Asset {} completed without a result (pipeline stage yielded null)",
                              testMetadata[i].Name);
            continue;
        }
        EXPECT_EQ(asset->GetGUID(), testMetadata[i].Guid);
        successfulAssets++;
    }

    // Expect at least some assets to succeed (texture, UI, binary should work)
    EXPECT_GE(successfulAssets, 3) << "At least 3 assets should load successfully";
    Logger::Log::Info("AssetLoadPipelineTest: {}/{} assets loaded successfully",
                successfulAssets, futures.size());
}

// One load records one run of each stage in the stage monitor, and no failure. The test
// asserts counts, not stage times: a speed number comes from a Release measurement.
TEST_F(AssetLoadPipelineTest, OneLoadRunsEachStageOnceAndNoStageFails) {
    auto performanceMonitor = &AssetTaskPerformanceMonitor::GetInstance();
    performanceMonitor->ResetMetrics();

    // Register the asset metadata with the registry first
    const auto& metadata = testMetadata[0];
    assetManager->GetRegistry().RegisterAssetMetadata(metadata);

    // Load a single asset to generate metrics
    auto future = assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::Normal);
    ASSERT_EQ(future.wait_for(std::chrono::milliseconds(10000)), std::future_status::ready);

    // Verify asset loaded successfully. The state is spelled out because a
    // null here is the load failing, not the wait expiring — and the suite has
    // no Logger sink to say why. residentRow separates "this GUID lost its
    // metadata to a path-conflict eviction" from every other load failure.
    SharedPtr<Asset> asset = future.get();
    AssetMetadata residentMetadata{};
    const bool residentRow =
        assetManager->GetRegistry().TryGetAssetMetadata(metadata.Guid, residentMetadata);
    ASSERT_NE(asset, nullptr)
        << "load resolved without an asset: suppressed=" << assetManager->IsLoadSuppressed(metadata.Guid)
        << " loaded=" << assetManager->IsAssetLoaded(metadata.Guid)
        << " inFlight=" << assetManager->GetInFlightLoadCount()
        << " residentRow=" << residentRow;

    auto pipelineMetrics = performanceMonitor->GetPipelineMetrics();

    // The pipeline is a blocking read on the AssetIOService followed by one
    // merged processing+registration job; the metric buckets keep their names.
    auto fileIOMetrics = performanceMonitor->GetTaskMetrics("AssetFileIOTask");
    auto processingMetrics = performanceMonitor->GetTaskMetrics("AssetProcessingTask");
    auto registrationMetrics = performanceMonitor->GetTaskMetrics("AssetRegistrationTask");

    EXPECT_EQ(fileIOMetrics.totalExecutions, 1u) << "file I/O stage runs";
    EXPECT_EQ(processingMetrics.totalExecutions, 1u) << "processing stage runs";
    EXPECT_EQ(registrationMetrics.totalExecutions, 1u) << "registration stage runs";
    EXPECT_EQ(fileIOMetrics.failureCount, 0u) << "file I/O stage failures";
    EXPECT_EQ(processingMetrics.failureCount, 0u) << "processing stage failures";
    EXPECT_EQ(registrationMetrics.failureCount, 0u) << "registration stage failures";

    EXPECT_FALSE(performanceMonitor->GeneratePerformanceReport().empty())
        << "the monitor must render a report for the stages it just recorded";

    std::cout << "[ MEASURE  ] stage times: fileIO " << fileIOMetrics.averageExecutionTimeMs
              << "ms, processing " << processingMetrics.averageExecutionTimeMs << "ms, registration "
              << registrationMetrics.averageExecutionTimeMs << "ms, total "
              << pipelineMetrics.totalPipelineTimeMs << "ms\n";
}

TEST_F(AssetLoadPipelineTest, BurstScanCompletesAllAndDrainsInFlight) {
    // Burst-scan conservation: every load resolves with a real asset, and the
    // in-flight dedupe map returns to empty (no leaked entries, no stranded
    // promises).
    const size_t numAssets = 64;
    const auto fleet = CreatePngFleet(numAssets, "burst_");

    std::vector<AssetFuture> futures;
    futures.reserve(fleet.size());
    for (const auto& metadata : fleet) {
        futures.push_back(assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::Normal));
    }

    for (size_t i = 0; i < futures.size(); ++i) {
        ASSERT_EQ(futures[i].wait_for(std::chrono::milliseconds(30000)), std::future_status::ready)
            << "asset " << i << " did not complete";
        SharedPtr<Asset> asset = futures[i].get();
        ASSERT_NE(asset, nullptr) << "asset " << i << " failed to load";
        EXPECT_EQ(asset->GetGUID(), fleet[i].Guid);
    }

    // The in-flight entry is erased inside the same completion callback that
    // resolves the promise, immediately after the resolve — poll briefly.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (assetManager->GetInFlightLoadCount() != 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_EQ(assetManager->GetInFlightLoadCount(), 0u)
        << "in-flight map must drain after a burst scan completes";

    // Every asset must be servable from the loaded cache now.
    for (const auto& metadata : fleet) {
        EXPECT_TRUE(assetManager->IsAssetLoaded(metadata.Guid));
    }
}

TEST_F(AssetLoadPipelineTest, CancelledLoadDoesNotSuppressRetry) {
    // A cancelled load is not a failure: a later load of the same GUID loads. Slow reads of missing files fill
    // the read queue, so the target load is still pending when the cancel lands.
    const auto gates = RegisterMissingAssets(8, "suppress_gate_");
    for (const auto& gate : gates) {
        (void)assetManager->LoadAssetAsync(gate.Guid, AssetLoadPriority::Normal);
    }

    const auto fleet = CreatePngFleet(1, "cancel_retry_");
    const GUID target = fleet[0].Guid;

    auto loadFuture = assetManager->LoadAssetAsync(target, AssetLoadPriority::Normal);
    // Public cancel trigger: unloading a GUID withdraws its in-flight load.
    assetManager->UnloadAsset(target);

    ASSERT_EQ(loadFuture.wait_for(std::chrono::milliseconds(10000)), std::future_status::ready)
        << "a cancelled load must still resolve its waiters";
    SharedPtr<Asset> firstResult = loadFuture.get(); // null when the cancel won; the asset when it lost

    // The pin: cancellation must not poison the suppression cache.
    EXPECT_FALSE(assetManager->IsLoadSuppressed(target))
        << "a cancelled load must not mark the GUID suppressed";

    // Re-request (Awaited jumps the still-saturated IO queue): the load must
    // actually run and succeed.
    auto retryFuture = assetManager->LoadAssetAsync(target, AssetLoadPriority::Awaited);
    ASSERT_EQ(retryFuture.wait_for(std::chrono::milliseconds(10000)), std::future_status::ready)
        << "retry after cancel did not complete";
    SharedPtr<Asset> retried = retryFuture.get();
    ASSERT_NE(retried, nullptr) << "retry after cancel must load the asset";
    EXPECT_TRUE(assetManager->IsAssetLoaded(target));

    std::cout << "[ REGIME   ] cancel-then-retry: first load "
              << (firstResult ? "completed (cancel lost)" : "cancelled") << "\n";
}

TEST_F(AssetLoadPipelineTest, FailedDecodeKeepsItsSpecificSuppressionReason) {
    // The decode job records why a load failed (for a render pipeline, its
    // parse errors) before the load completes. The completion records the
    // generic failure only for a GUID with no record, so the suppression reason
    // callers read stays the decode job's.
    const std::string payload = "{ this is not json";
    const auto path = testDir / "malformed_pipeline.rendergraph";
    {
        std::ofstream file(path, std::ios::binary);
        file << payload;
    }
    AssetMetadata metadata =
        MakeMetadata(assetManager->GetRegistry(), path, payload, AssetType::RenderPipeline);
    assetManager->GetRegistry().RegisterAssetMetadata(metadata);

    auto loadFuture = assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::High);
    ASSERT_EQ(loadFuture.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "the failed load must still resolve its waiters";
    EXPECT_EQ(loadFuture.get(), nullptr);

    String reason;
    ASSERT_TRUE(assetManager->IsLoadSuppressed(metadata.Guid, &reason)) << "a failed decode suppresses retries";
    EXPECT_TRUE(reason.starts_with("Failed to load '")) << reason;
    EXPECT_NE(reason.find("JSON parse failed"), std::string::npos) << reason;
}

namespace {

constexpr auto kDecodeTestTimeout = std::chrono::seconds(10);
constexpr int kTestAudioFactoryPriority = 1000;

// Counts completed file reads matching a filename and clears the hook on exit.
class ScopedReadCounter final {
public:
    ScopedReadCounter(FileSystem::FileReadQueue& queue, std::filesystem::path filename)
        : m_Queue(queue), m_Count(std::make_shared<std::atomic<int>>(0)) {
        auto count = m_Count;
        m_Queue.SetAfterReadHookForTests(
            [count, targetName = FoldPathCaseForCompare(filename)](const FileSystem::FileRead& read,
                                                                   const FileSystem::FileReadResult& result) {
                if (read.Path && FoldPathCaseForCompare(read.Path->filename()) == targetName &&
                    result.Status == FileSystem::FileReadStatus::Complete) {
                    count->fetch_add(1, std::memory_order_release);
                }
            });
    }

    ~ScopedReadCounter() { m_Queue.SetAfterReadHookForTests({}); }

    ScopedReadCounter(const ScopedReadCounter&) = delete;
    ScopedReadCounter& operator=(const ScopedReadCounter&) = delete;

    int Load() const { return m_Count->load(std::memory_order_acquire); }

private:
    FileSystem::FileReadQueue& m_Queue;
    std::shared_ptr<std::atomic<int>> m_Count;
};

// Non-AudioAsset stub registered under AssetType::Audio to verify audio decode refuses it.
class StubNonAudioAsset final : public Asset {
public:
    StubNonAudioAsset(const GUID& guid, const std::filesystem::path& path,
                      std::shared_ptr<std::atomic<int>> loadCalls)
        : Asset(guid, AssetType::Audio, path), m_LoadCalls(std::move(loadCalls)) {}

    bool Load() override { return false; }

    bool LoadFromData(std::span<const uint8>) override {
        m_LoadCalls->fetch_add(1, std::memory_order_release);
        SetState(AssetState::Loaded);
        return true;
    }

    void Unload() override { SetState(AssetState::Unloaded); }

private:
    std::shared_ptr<std::atomic<int>> m_LoadCalls;
};

} // namespace

TEST_F(AssetLoadPipelineTest, FailedModelDecodeSuppressesRetriesWithCanonicalPathReason) {
    const std::string payload = "v invalid vertex data\nf 999/999/999\n";
    const auto path = testDir / "CorruptModel.obj";
    {
        std::ofstream file(path, std::ios::binary);
        file << payload;
    }
    const std::filesystem::path canonicalPath = std::filesystem::canonical(path);
    AssetMetadata metadata = MakeMetadata(assetManager->GetRegistry(), path, payload, AssetType::Model);
    assetManager->GetRegistry().RegisterAssetMetadata(metadata);

    ScopedReadCounter readCounter(*readQueue, path.filename());

    auto firstLoad = assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::High);
    ASSERT_EQ(firstLoad.wait_for(kDecodeTestTimeout), std::future_status::ready)
        << "the failed model load must resolve its waiters";
    EXPECT_EQ(firstLoad.get(), nullptr);
    EXPECT_EQ(readCounter.Load(), 1);

    String reason;
    ASSERT_TRUE(assetManager->IsLoadSuppressed(metadata.Guid, &reason))
        << "a failed model decode must suppress retries";
    EXPECT_EQ(reason, "Failed to load '" + PathToUtf8(canonicalPath) + "'");

    auto secondLoad = assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::High);
    ASSERT_EQ(secondLoad.wait_for(kDecodeTestTimeout), std::future_status::ready)
        << "a suppressed retry must resolve immediately";
    EXPECT_EQ(secondLoad.get(), nullptr);
    EXPECT_EQ(readCounter.Load(), 1)
        << "a suppressed model must not re-read or re-decode on a second request";
}

TEST_F(AssetLoadPipelineTest, FailedAudioDecodeSuppressesRetriesWithCanonicalPathReason) {
    const std::string payload("RIFF\xff\xff\xff\xff" "WAVE", 12);
    const auto path = testDir / "CorruptAudio.wav";
    {
        std::ofstream file(path, std::ios::binary);
        file.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    const std::filesystem::path canonicalPath = std::filesystem::canonical(path);
    AssetMetadata metadata = MakeMetadata(assetManager->GetRegistry(), path, payload, AssetType::Audio);
    assetManager->GetRegistry().RegisterAssetMetadata(metadata);

    ScopedReadCounter readCounter(*readQueue, path.filename());

    auto firstLoad = assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::High);
    ASSERT_EQ(firstLoad.wait_for(kDecodeTestTimeout), std::future_status::ready)
        << "the failed audio load must resolve its waiters";
    EXPECT_EQ(firstLoad.get(), nullptr);
    EXPECT_EQ(readCounter.Load(), 1);

    String reason;
    ASSERT_TRUE(assetManager->IsLoadSuppressed(metadata.Guid, &reason))
        << "a failed audio decode must suppress retries";
    EXPECT_EQ(reason, "Failed to load '" + PathToUtf8(canonicalPath) + "'");

    auto secondLoad = assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::High);
    ASSERT_EQ(secondLoad.wait_for(kDecodeTestTimeout), std::future_status::ready)
        << "a suppressed retry must resolve immediately";
    EXPECT_EQ(secondLoad.get(), nullptr);
    EXPECT_EQ(readCounter.Load(), 1)
        << "a suppressed audio clip must not re-read or re-decode on a second request";
}

TEST_F(AssetLoadPipelineTest, AudioDecodeRejectsNonAudioAssetFactoryWithoutFallback) {
    auto loadCalls = std::make_shared<std::atomic<int>>(0);
    AssetTypeRegistry& typeRegistry = assetManager->GetAssetTypeRegistry();
    typeRegistry.UnregisterAssetType(AssetType::Audio);
    ASSERT_TRUE(typeRegistry.RegisterAssetType(AssetTypeRegistration(
        AssetType::Audio, {".wav"},
        [loadCalls](const AssetMetadata& metadata) -> SharedPtr<Asset> {
            return std::make_shared<StubNonAudioAsset>(metadata.Guid, metadata.Path, loadCalls);
        },
        kTestAudioFactoryPriority)));

    const AssetMetadata& metadata = testMetadata[2]; // audio_clip.wav
    ASSERT_EQ(metadata.Type, AssetType::Audio);
    assetManager->GetRegistry().RegisterAssetMetadata(metadata);
    const std::filesystem::path canonicalPath = std::filesystem::canonical(metadata.Path);

    auto loadFuture = assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::High);
    ASSERT_EQ(loadFuture.wait_for(kDecodeTestTimeout), std::future_status::ready)
        << "an audio load with a non-AudioAsset factory must still resolve";
    EXPECT_EQ(loadFuture.get(), nullptr);
    EXPECT_EQ(loadCalls->load(std::memory_order_acquire), 0)
        << "audio decode must not fall back to Asset::LoadFromData for non-AudioAsset instances";

    String reason;
    ASSERT_TRUE(assetManager->IsLoadSuppressed(metadata.Guid, &reason))
        << "rejecting a non-AudioAsset instance must suppress retries";
    EXPECT_TRUE(reason.starts_with("Failed to load '" + PathToUtf8(canonicalPath) + "'")) << reason;
    EXPECT_NE(reason.find("AudioAsset"), std::string::npos) << reason;
}

TEST_F(AssetLoadPipelineTest, CancelledDecodeDoesNotSuppressRetries) {
    struct DecodeCase {
        const char* Filename;
        AssetType Type;
        std::string Payload;
    };
    const std::vector<DecodeCase> decodeCases = {
        {"cancelled_pipeline.rendergraph", AssetType::RenderPipeline, "{ this is not json"},
        {"cancelled_model.obj", AssetType::Model, "v invalid vertex data\nf 999/999/999\n"},
        {"cancelled_audio.wav", AssetType::Audio, std::string("RIFF\xff\xff\xff\xff" "WAVE", 12)},
    };

    auto cancelled = std::make_shared<std::atomic<bool>>(true);
    auto live = std::make_shared<std::atomic<bool>>(false);
    for (const DecodeCase& decodeCase : decodeCases) {
        const auto path = testDir / decodeCase.Filename;
        SCOPED_TRACE(decodeCase.Filename);
        {
            std::ofstream file(path, std::ios::binary);
            file.write(decodeCase.Payload.data(), static_cast<std::streamsize>(decodeCase.Payload.size()));
        }
        const std::filesystem::path canonicalPath = std::filesystem::canonical(path);
        AssetMetadata metadata =
            MakeMetadata(assetManager->GetRegistry(), path, decodeCase.Payload, decodeCase.Type);
        assetManager->GetRegistry().RegisterAssetMetadata(metadata);
        const Vector<uint8> bytes(decodeCase.Payload.begin(), decodeCase.Payload.end());

        EXPECT_EQ(DecodeAssetPayload(*assetManager, metadata.Guid, metadata, ByteBuffer::CopyOf(bytes), cancelled),
                  nullptr);
        EXPECT_FALSE(assetManager->IsLoadSuppressed(metadata.Guid))
            << "a cancelled decode must not suppress retries";

        EXPECT_EQ(DecodeAssetPayload(*assetManager, metadata.Guid, metadata, ByteBuffer::CopyOf(bytes), live),
                  nullptr);
        String reason;
        ASSERT_TRUE(assetManager->IsLoadSuppressed(metadata.Guid, &reason))
            << "an uncancelled decode failure must suppress retries";
        EXPECT_TRUE(reason.starts_with("Failed to load '" + PathToUtf8(canonicalPath) + "'")) << reason;
    }
}

TEST_F(AssetLoadPipelineTest, FailedAssetCreationSuppressesRetriesWhenNotCancelled) {
    assetManager->GetAssetTypeRegistry().UnregisterAssetType(AssetType::Video);

    const std::string payload = "unregistered payload";
    const auto path = testDir / "unregistered_asset.unregisteredvideo";
    {
        std::ofstream file(path, std::ios::binary);
        file << payload;
    }
    const std::filesystem::path canonicalPath = std::filesystem::canonical(path);
    AssetMetadata metadata = MakeMetadata(assetManager->GetRegistry(), path, payload, AssetType::Video);
    assetManager->GetRegistry().RegisterAssetMetadata(metadata);
    const Vector<uint8> bytes(payload.begin(), payload.end());

    auto cancelled = std::make_shared<std::atomic<bool>>(true);
    auto live = std::make_shared<std::atomic<bool>>(false);

    EXPECT_EQ(DecodeAssetPayload(*assetManager, metadata.Guid, metadata, ByteBuffer::CopyOf(bytes), cancelled),
              nullptr);
    EXPECT_FALSE(assetManager->IsLoadSuppressed(metadata.Guid))
        << "a cancelled asset creation failure must not suppress retries";

    EXPECT_EQ(DecodeAssetPayload(*assetManager, metadata.Guid, metadata, ByteBuffer::CopyOf(bytes), live), nullptr);
    String reason;
    ASSERT_TRUE(assetManager->IsLoadSuppressed(metadata.Guid, &reason))
        << "an uncancelled asset creation failure must suppress retries";
    EXPECT_TRUE(reason.starts_with("Failed to create Video asset instance for '" + PathToUtf8(canonicalPath) + "'"))
        << reason;
}

TEST_F(AssetLoadPipelineTest, EjectDuringScanCancelsQueuedBacklog) {
    // Eject contract (design §3.3): unregistering a source mid-scan cancels
    // that source's queued in-flight loads and returns promptly — bounded by
    // genuinely running reads/decodes, never by the queued backlog. The
    // backlog here is 80 missing-file reads (each burns the ~50ms open-retry
    // window on a reader; ≥2s if actually drained on 2 readers) with 40 real
    // PNGs queued behind them.
    const auto gates = RegisterMissingAssets(80, "eject_gate_");
    const auto fleet = CreatePngFleet(40, "eject_");

    std::vector<AssetFuture> futures;
    futures.reserve(gates.size() + fleet.size());
    for (const auto& gate : gates) {
        futures.push_back(assetManager->LoadAssetAsync(gate.Guid, AssetLoadPriority::Normal));
    }
    for (const auto& metadata : fleet) {
        futures.push_back(assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::Normal));
    }

    std::atomic<bool> unregistered{false};
    const auto ejectStart = std::chrono::steady_clock::now();
    ASSERT_TRUE(assetManager->BeginUnregisterSource(
        "project", [&unregistered](bool) { unregistered.store(true, std::memory_order_release); }));
    const auto ejectMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - ejectStart).count();

    // The eject no longer waits on the thread that asks for it: it records the
    // loads it must outlast and finishes from Update once they resolve. Drive
    // that here, then assert what the old blocking contract asserted at return.
    const auto drainDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!unregistered.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < drainDeadline) {
        assetManager->Update();
        std::this_thread::yield();
    }
    ASSERT_TRUE(unregistered.load(std::memory_order_acquire)) << "eject never drained";

    size_t loaded = 0;
    size_t cancelledOrFailed = 0;
    for (size_t i = 0; i < futures.size(); ++i) {
        ASSERT_EQ(futures[i].wait_for(std::chrono::milliseconds(0)), std::future_status::ready)
            << "load " << i << " not resolved when the eject finished";
        SharedPtr<Asset> asset;
        try {
            asset = futures[i].get();
        } catch (const std::exception&) {
            asset = nullptr;
        }
        if (asset)
            ++loaded;
        else
            ++cancelledOrFailed;
    }

    std::cout << "[ REGIME   ] eject-mid-scan: " << ejectMs << "ms, " << loaded
              << " loaded / " << cancelledOrFailed << " cancelled-or-failed of "
              << futures.size() << "\n";

    // The queued PNG backlog must have been cancelled, not loaded — this is
    // the prompt-return contract stated as an outcome instead of a stopwatch.
    // A drained backlog would have loaded the fleet; a handful may genuinely
    // complete (claimed reads / running decodes survive). ejectMs is reported
    // above but not asserted: its tail overlaps the ~2s drain floor on a
    // contended box (83-380ms across three runs at processor-queue-length 121,
    // 2026-08-10 Debug), so the clock cannot separate the two behaviours.
    EXPECT_LT(loaded, fleet.size() / 2) << "eject loaded the backlog instead of cancelling it";
    EXPECT_EQ(assetManager->GetInFlightLoadCount(), 0u);
}

TEST_F(AssetLoadPipelineTest, ShutdownMidScanResolvesAllPromises) {
    // Shutdown-correctness (design R2): tearing the manager and the pool down
    // in engine order (AssetIOService stops inside AssetManager::Shutdown,
    // pool afterwards) while a scan is in flight must resolve every waiter —
    // reads still queued are abandoned by the IO service, decode jobs still
    // queued are Cancelled by the pool's shutdown drain and resolve through
    // the OnFailure path. No promise may strand, nothing may hang.
    const size_t numAssets = 100;
    const auto fleet = CreatePngFleet(numAssets, "shutdown_scan_");

    std::vector<AssetFuture> futures;
    futures.reserve(fleet.size());
    for (const auto& metadata : fleet) {
        futures.push_back(assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::Normal));
    }

    // Engine teardown order: AssetManager (stops the AssetIOService) before
    // the JobSystem pool.
    assetManager->Shutdown();
    jobSystem->Shutdown();

    // Every future must be resolved — loaded, failed, or cancelled — with no
    // residual waiter. Generous per-future timeout only as a hang backstop.
    size_t loaded = 0;
    size_t abandoned = 0;
    for (size_t i = 0; i < futures.size(); ++i) {
        ASSERT_EQ(futures[i].wait_for(std::chrono::milliseconds(5000)), std::future_status::ready)
            << "asset " << i << " promise stranded across shutdown";
        SharedPtr<Asset> asset;
        try {
            asset = futures[i].get();
        } catch (const std::exception&) {
            asset = nullptr; // an exceptional resolution still counts as resolved
        }
        if (asset)
            ++loaded;
        else
            ++abandoned;
    }

    Logger::Log::Info("AssetLoadPipelineTest: shutdown-mid-scan resolved {} loaded / {} abandoned",
                      loaded, abandoned);
    // Visible in gtest output (the suite adds no Logger sink): lets a rerun
    // confirm the regime — abandoned > 0 means shutdown genuinely raced
    // in-flight loads rather than landing after the scan finished.
    std::cout << "[ REGIME   ] shutdown-mid-scan: " << loaded << " loaded / "
              << abandoned << " abandoned\n";
    EXPECT_EQ(loaded + abandoned, numAssets);
}

TEST_F(AssetLoadPipelineTest, ShutdownMidScanDrainsDecodesAndLeavesPoolHealthy) {
    // Engine-teardown-order UAF guard (S2 audit C2): the engine destroys the
    // AssetManager BEFORE the JobSystem pool, so AssetManager::Shutdown must
    // leave nothing in the pool that references the manager. Contract pinned
    // here: (1) every load promise is resolved by the time Shutdown returns
    // (queued decodes cancelled, running decodes waited out), (2) destroying
    // the manager while the pool keeps running causes no UAF, (3) the pool
    // stays healthy for unrelated work afterwards.
    const size_t numAssets = 100;
    const auto fleet = CreatePngFleet(numAssets, "drain_scan_");

    std::vector<AssetFuture> futures;
    futures.reserve(fleet.size());
    for (const auto& metadata : fleet) {
        futures.push_back(assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::Normal));
    }

    assetManager->Shutdown(); // pool deliberately still running (engine order)

    size_t loaded = 0;
    size_t abandoned = 0;
    for (size_t i = 0; i < futures.size(); ++i) {
        ASSERT_EQ(futures[i].wait_for(std::chrono::milliseconds(0)), std::future_status::ready)
            << "load " << i << " not resolved when Shutdown returned — the drain contract is broken";
        SharedPtr<Asset> asset;
        try {
            asset = futures[i].get();
        } catch (const std::exception&) {
            asset = nullptr;
        }
        if (asset)
            ++loaded;
        else
            ++abandoned;
    }
    EXPECT_EQ(assetManager->GetInFlightLoadCount(), 0u)
        << "in-flight entries survived Shutdown";

    // The UAF window: manager destroyed, pool still running. Any decode job
    // or callback still referencing the manager crashes/corrupts here.
    assetManager.reset();

    // The pool must remain fully usable for unrelated work.
    std::atomic<bool> poolStillWorks{false};
    auto probe = jobSystem->Submit([&poolStillWorks] { poolStillWorks.store(true); });
    ASSERT_TRUE(probe.IsValid());
    probe.Wait();
    EXPECT_TRUE(poolStillWorks.load()) << "pool unhealthy after AssetManager teardown";

    std::cout << "[ REGIME   ] shutdown-drain: " << loaded << " loaded / " << abandoned
              << " cancelled of " << numAssets << " (pool healthy: "
              << (poolStillWorks.load() ? "yes" : "no") << ")\n";
}

TEST_F(AssetLoadPipelineTest, CancelledDecodesReleaseTheDecodeGate) {
    // A queued decode that a cancel takes back releases its slot in the decode gate. If each such cancel leaks a
    // slot, the gate shuts and no load decodes again.
    //
    // Deterministic shape: a private 4-worker pool fully occupied by blocker
    // tasks so submitted decodes stay queued; gate capped at 2 via env; two
    // loads submit decodes (both slots taken), both loads cancelled (cancel
    // wins — workers are blocked), blockers released, then two FRESH loads
    // must still complete. With the leak, the fresh loads never decode.
#ifdef _WIN32
    _putenv_s("GE_ASSET_DECODE_MAX", "2");
#else
    setenv("GE_ASSET_DECODE_MAX", "2", 1);
#endif
    const auto localDir = TestUtils::MakeUniqueTempDirectory("decode_gate_cancel_test");
    std::filesystem::create_directories(localDir);
    // Declared before the pool: a blocker can still read it after the release.
    std::atomic<bool> release{false};
    auto localPool = std::make_unique<JobSystem::WorkStealingThreadPool>(4);
    auto localReadQueue = std::make_unique<FileSystem::FileReadQueue>(*localPool);
    auto localAm = std::make_unique<AssetManager>();
    localAm->Initialize(localDir, localReadQueue.get());
#ifdef _WIN32
    _putenv_s("GE_ASSET_DECODE_MAX", "");
#else
    unsetenv("GE_ASSET_DECODE_MAX");
#endif

    // Four 1x1 PNGs registered with the LOCAL manager.
    const std::string content = PngData();
    std::vector<AssetMetadata> fleet;
    for (int i = 0; i < 4; ++i) {
        const auto path = localDir / ("gate_" + std::to_string(i) + ".png");
        std::ofstream file(path, std::ios::binary);
        file << content;
        file.close();
        AssetMetadata metadata =
            MakeMetadata(localAm->GetRegistry(), path, content, AssetType::Texture);
        localAm->GetRegistry().RegisterAssetMetadata(metadata);
        fleet.push_back(std::move(metadata));
    }

    // Occupy every pool worker so submitted decode tasks cannot start.
    std::vector<JobSystem::TaskHandle> blockers;
    for (int i = 0; i < 4; ++i) {
        blockers.push_back(localPool->Submit([&release] {
            while (!release.load(std::memory_order_relaxed))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }));
    }

    // Two loads: reads complete on the read queue, decode submissions take
    // both gate slots and queue behind the blockers.
    auto fut0 = localAm->LoadAssetAsync(fleet[0].Guid, AssetLoadPriority::Normal);
    auto fut1 = localAm->LoadAssetAsync(fleet[1].Guid, AssetLoadPriority::Normal);
    // Settle, not a readiness wait: both reads must finish and their decodes
    // must take the two gate slots before the cancels land. Too short and the
    // cancels beat the decode submissions, leaving no occupied slot to leak —
    // the test would pass without exercising anything.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    // Cancel both (public trigger: unload withdraws the in-flight load): the
    // queued decode envelopes are dropped without running.
    localAm->UnloadAsset(fleet[0].Guid);
    localAm->UnloadAsset(fleet[1].Guid);

    // Free the workers; the pool pops and discards the cancelled envelopes,
    // which must release their gate slots.
    release.store(true, std::memory_order_relaxed);
    for (auto& b : blockers)
        b.Wait();

    // The gate must admit new decodes: two fresh loads complete.
    auto fut2 = localAm->LoadAssetAsync(fleet[2].Guid, AssetLoadPriority::Normal);
    auto fut3 = localAm->LoadAssetAsync(fleet[3].Guid, AssetLoadPriority::Normal);
    ASSERT_EQ(fut2.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "decode gate wedged: cancelled decode leaked its occupancy slot";
    ASSERT_EQ(fut3.wait_for(std::chrono::seconds(10)), std::future_status::ready)
        << "decode gate wedged: cancelled decode leaked its occupancy slot";
    EXPECT_NE(fut2.get(), nullptr);
    EXPECT_NE(fut3.get(), nullptr);

    localAm->Shutdown();
    localAm.reset();
    localReadQueue.reset();
    localPool->Shutdown();
    localPool.reset();
    std::filesystem::remove_all(localDir);
}

namespace {

// Holds every decode of a file named hold_* inside the decode job until the
// test releases it, so a load can be observed while it is genuinely in flight.
// Everything else parses normally. Every decode records its thread.
class HeldBinaryParser : public AssetParser {
public:
    AssetType GetAssetType() const override { return AssetType::Unknown; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".bin"}; }
    int GetPriority() const override { return 1000; }
    std::string GetName() const override { return "HeldBinaryParser"; }

    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager& assetManager) override {
        DecodeThread.store(std::this_thread::get_id(), std::memory_order_release);
        if (metadata.Path.OnDisk().filename().string().rfind("hold", 0) == 0) {
            Entered.fetch_add(1, std::memory_order_release);
            if (Gate.wait_for(kHeldDecodeTimeout) != std::future_status::ready)
                ADD_FAILURE() << "A held decode was not released in " << kHeldDecodeTimeout.count()
                              << " s: it ran on the thread that holds it, not on a worker of the manager's job system";
        }
        return m_Inner.Parse(metadata, assetManager);
    }

    /// Incremented as each held decode enters, before it blocks.
    std::atomic<int> Entered{0};
    /// Released by the test to let the held decodes through.
    std::shared_future<void> Gate;
    /// The thread of the latest decode, held or not.
    std::atomic<std::thread::id> DecodeThread{};

private:
    BinaryAssetParser m_Inner;
};

bool WaitForDecodeToEnter(const HeldBinaryParser& parser,
                          std::chrono::seconds budget = std::chrono::seconds(20)) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (parser.Entered.load(std::memory_order_acquire) < 1) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

// Callback-observation state, owned by shared_ptr so the callback stays valid
// even if it is delivered after the test body has returned.
struct CallbackProbe {
    std::atomic<bool> Fired{false};
    std::atomic<bool> Ok{false};
};

} // namespace

TEST_F(AssetLoadPipelineTest, DiscardedHandleStillDeliversTheCompletionCallback) {
    // Fire-and-forget is the documented contract of LoadAsset(guid, callback),
    // and nearly every call site in the engine uses it that way: it asks for a
    // load, keeps no handle, and expects the callback. The held parser pins the
    // load in flight so the callback is registered on the in-flight entry (the
    // path a resident or already-finished asset skips).
    auto held = std::make_shared<HeldBinaryParser>();
    std::promise<void> release;
    held->Gate = release.get_future().share();
    ASSERT_TRUE(assetManager->GetParserRegistry().RegisterParser(held, held->GetPriority()));

    const std::string payload = "held payload";
    const auto path = testDir / "hold_deliver.bin";
    {
        std::ofstream file(path, std::ios::binary);
        file << payload;
    }
    AssetMetadata metadata =
        MakeMetadata(assetManager->GetRegistry(), path, payload, AssetType::Unknown);
    assetManager->GetRegistry().RegisterAssetMetadata(metadata);
    ASSERT_FALSE(assetManager->IsAssetLoaded(metadata.Guid));

    auto probe = std::make_shared<CallbackProbe>();
    assetManager->LoadAsset(
        metadata.Guid,
        [probe](Result<SharedPtr<Asset>, AssetError> result) {
            probe->Ok.store(result.IsOk() && result.Value() != nullptr, std::memory_order_release);
            probe->Fired.store(true, std::memory_order_release);
        },
        AssetLoadPriority::High);

    ASSERT_TRUE(WaitForDecodeToEnter(*held)) << "the load never reached its decode";
    release.set_value();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!probe->Fired.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    EXPECT_TRUE(probe->Fired.load(std::memory_order_acquire))
        << "LoadAsset(guid, callback) never delivered its callback when the caller kept no handle";
    EXPECT_TRUE(probe->Ok.load(std::memory_order_acquire))
        << "the callback fired but did not carry the loaded asset";
    EXPECT_TRUE(assetManager->IsAssetLoaded(metadata.Guid))
        << "the load itself must have completed";
}

TEST_F(AssetLoadPipelineTest, CancellingTheHandleWithholdsTheCompletionCallback) {
    // The other half of the contract: cancellation is explicit. A caller that
    // keeps the handle to scope the callback to its own lifetime withdraws the
    // request by calling Cancel(), and the callback must then not fire.
    auto held = std::make_shared<HeldBinaryParser>();
    std::promise<void> release;
    held->Gate = release.get_future().share();
    ASSERT_TRUE(assetManager->GetParserRegistry().RegisterParser(held, held->GetPriority()));

    const std::string payload = "held payload";
    const auto path = testDir / "hold_cancel.bin";
    {
        std::ofstream file(path, std::ios::binary);
        file << payload;
    }
    AssetMetadata metadata =
        MakeMetadata(assetManager->GetRegistry(), path, payload, AssetType::Unknown);
    assetManager->GetRegistry().RegisterAssetMetadata(metadata);

    auto probe = std::make_shared<CallbackProbe>();
    AssetLoadHandle handle = assetManager->LoadAsset(
        metadata.Guid,
        [probe](Result<SharedPtr<Asset>, AssetError>) {
            probe->Fired.store(true, std::memory_order_release);
        },
        AssetLoadPriority::High);

    ASSERT_TRUE(WaitForDecodeToEnter(*held)) << "the load never reached its decode";
    handle.Cancel();
    release.set_value();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (assetManager->GetInFlightLoadCount() != 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(assetManager->GetInFlightLoadCount(), 0u) << "the cancelled load never completed";

    EXPECT_FALSE(probe->Fired.load(std::memory_order_acquire))
        << "a cancelled request must not deliver its callback";
}

// LoadAssetAsync hands the load to the pool and returns: the decode runs on a pool
// thread, never on the thread that asks for the load.
TEST_F(AssetLoadPipelineTest, TheDecodeRunsOffTheThreadThatAsksForTheLoad) {
    auto parser = std::make_shared<HeldBinaryParser>();
    ASSERT_TRUE(assetManager->GetParserRegistry().RegisterParser(parser, parser->GetPriority()));

    const std::string payload = "decode thread payload";
    const auto path = testDir / "decode_thread.bin";
    {
        std::ofstream file(path, std::ios::binary);
        file << payload;
    }
    AssetMetadata metadata =
        MakeMetadata(assetManager->GetRegistry(), path, payload, AssetType::Unknown);
    assetManager->GetRegistry().RegisterAssetMetadata(metadata);

    auto future = assetManager->LoadAssetAsync(metadata.Guid, AssetLoadPriority::Normal);
    ASSERT_EQ(future.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    ASSERT_NE(future.get(), nullptr);

    const std::thread::id decodeThread = parser->DecodeThread.load(std::memory_order_acquire);
    ASSERT_NE(decodeThread, std::thread::id()) << "the load did not decode through the test parser";
    EXPECT_NE(decodeThread, std::this_thread::get_id()) << "the load decoded on the thread that asked for it";
}

namespace {

constexpr const char* kProbeMetaKey = "shutdownProbe";
constexpr const char* kProbeMetaValue = "registry alive";
// How long the probe waits for the decode to start and for Shutdown to cancel it.
constexpr auto kProbeTimeout = std::chrono::seconds(20);

// Holds the decode of a file named hold_* until Shutdown cancels it, then reads
// the file's own meta value from the registry: the read ModelAsset::PostLoad
// makes for its LOD slots. Everything else parses normally.
class ShutdownProbeParser : public AssetParser {
public:
    AssetType GetAssetType() const override { return AssetType::Unknown; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".bin"}; }
    int GetPriority() const override { return 1000; }
    std::string GetName() const override { return "ShutdownProbeParser"; }

    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager& assetManager) override {
        if (metadata.Path.OnDisk().filename().string().rfind("hold", 0) == 0) {
            Entered.store(true, std::memory_order_release);
            const auto deadline = std::chrono::steady_clock::now() + kProbeTimeout;
            while (!IsAssetDecodeCancelled() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            SawCancel.store(IsAssetDecodeCancelled(), std::memory_order_release);
            std::string value;
            const bool found = assetManager.GetRegistry().TryGetMetaValue(metadata.Path, kProbeMetaKey, value);
            ReadMetaValue.store(found && value == kProbeMetaValue, std::memory_order_release);
        }
        return m_Inner.Parse(metadata, assetManager);
    }

    std::atomic<bool> Entered{false};
    std::atomic<bool> SawCancel{false};
    std::atomic<bool> ReadMetaValue{false};

private:
    BinaryAssetParser m_Inner;
};

} // namespace

TEST(AssetManagerShutdown, KeepsTheRegistryUntilRunningDecodesFinish) {
    // A decode still running when Shutdown starts reads the registry. Shutdown
    // cancels the decode and waits for it before it shuts the registry down, so
    // the read finds the asset's value instead of a released store. The asset
    // database file gives the registry the project store that holds meta values.
    const auto root = TestUtils::MakeUniqueTempDirectory("asset_manager_shutdown_registry");
    std::filesystem::create_directories(root / "Assets");
    const std::string payload = "held payload";
    const auto path = root / "Assets" / "hold_shutdown.bin";
    {
        std::ofstream file(path, std::ios::binary);
        file << payload;
    }

    JobSystem::WorkStealingThreadPool pool(2);
    FileSystem::FileReadQueue readQueue{pool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(root / "Assets", &readQueue, root / "AssetDatabase.assetdb",
                                  root / ".Cache" / "AssetDatabase"));
    assets.WaitForStartupScan();
    auto probe = std::make_shared<ShutdownProbeParser>();
    ASSERT_TRUE(assets.GetParserRegistry().RegisterParser(probe, probe->GetPriority()));
    const GUID guid = assets.ResolveAssetGuid("hold_shutdown.bin");
    ASSERT_FALSE(guid.IsNull());
    ASSERT_TRUE(assets.GetRegistry().SetMetaValue(path, kProbeMetaKey, kProbeMetaValue));

    AssetFuture future = assets.LoadAssetAsync(guid, AssetLoadPriority::High);
    const auto deadline = std::chrono::steady_clock::now() + kProbeTimeout;
    while (!probe->Entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_TRUE(probe->Entered.load(std::memory_order_acquire)) << "the load never reached its decode";

    assets.Shutdown();

    EXPECT_TRUE(probe->SawCancel.load(std::memory_order_acquire))
        << "Shutdown returned without cancelling the running decode";
    EXPECT_TRUE(probe->ReadMetaValue.load(std::memory_order_acquire))
        << "the running decode read the registry after Shutdown had shut it down";
    EXPECT_EQ(future.wait_for(std::chrono::milliseconds(0)), std::future_status::ready)
        << "the load was not resolved when Shutdown returned";
    EXPECT_EQ(assets.GetInFlightLoadCount(), 0u) << "the in-flight entry survived Shutdown";

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

namespace {

// Records whether a decode ran on a compute worker of the queue's pool or of the other pool.
class PoolProbeParser : public AssetParser {
public:
    PoolProbeParser(const JobSystem::WorkStealingThreadPool* queuePool,
                    const JobSystem::WorkStealingThreadPool* otherPool)
        : m_QueuePool(queuePool), m_OtherPool(otherPool) {}

    AssetType GetAssetType() const override { return AssetType::Unknown; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".bin"}; }
    int GetPriority() const override { return 1000; }
    std::string GetName() const override { return "PoolProbeParser"; }

    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager& assetManager) override {
        RanOnQueuePool.store(JobSystem::WorkStealingThreadPool::IsComputeWorkerOf(m_QueuePool),
                             std::memory_order_release);
        RanOnOtherPool.store(JobSystem::WorkStealingThreadPool::IsComputeWorkerOf(m_OtherPool),
                             std::memory_order_release);
        Entered.store(true, std::memory_order_release);
        return m_Inner.Parse(metadata, assetManager);
    }

    std::atomic<bool> Entered{false};
    std::atomic<bool> RanOnQueuePool{false};
    std::atomic<bool> RanOnOtherPool{false};

private:
    const JobSystem::WorkStealingThreadPool* m_QueuePool;
    const JobSystem::WorkStealingThreadPool* m_OtherPool;
    BinaryAssetParser m_Inner;
};

} // namespace

TEST(AssetManagerReadQueue, LoadsRunOnThePoolOfTheQueueItIsGiven) {
    // The manager takes its job system from the file read queue. With two pools in the
    // process, a load decodes on a worker of the queue's pool and on no worker of the other pool.
    const auto root = TestUtils::MakeUniqueTempDirectory("asset_manager_read_queue_pool");
    std::filesystem::create_directories(root / "Assets");
    {
        std::ofstream file(root / "Assets" / "probe.bin", std::ios::binary);
        file << "probe payload";
    }

    JobSystem::WorkStealingThreadPool otherPool(2);
    JobSystem::WorkStealingThreadPool queuePool(2);
    FileSystem::FileReadQueue readQueue{queuePool};
    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(root / "Assets", &readQueue, root / "AssetDatabase.assetdb",
                                  root / ".Cache" / "AssetDatabase"));
    assets.WaitForStartupScan();
    auto probe = std::make_shared<PoolProbeParser>(&queuePool, &otherPool);
    ASSERT_TRUE(assets.GetParserRegistry().RegisterParser(probe, probe->GetPriority()));
    const GUID guid = assets.ResolveAssetGuid("probe.bin");
    ASSERT_FALSE(guid.IsNull());

    AssetFuture future = assets.LoadAssetAsync(guid, AssetLoadPriority::High);
    ASSERT_EQ(future.wait_for(kProbeTimeout), std::future_status::ready) << "the load did not finish";
    ASSERT_TRUE(probe->Entered.load(std::memory_order_acquire)) << "the load never reached the decode";
    EXPECT_TRUE(probe->RanOnQueuePool.load(std::memory_order_acquire))
        << "the decode did not run on a worker of the queue's pool";
    EXPECT_FALSE(probe->RanOnOtherPool.load(std::memory_order_acquire))
        << "the decode ran on a worker of the other pool";

    assets.Shutdown();
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

namespace {

// The file names that the queue's reads open, one entry per try.
struct ReadQueueRecord {
    std::mutex Mutex;
    std::vector<std::string> Names;

    void Watch(FileSystem::FileReadQueue& queue) {
        queue.SetBeforeReadHookForTests([this](const FileSystem::FileRead& read) {
            std::lock_guard<std::mutex> lock(Mutex);
            Names.push_back(read.Path->filename().string());
        });
    }
    size_t Count(const std::string& name) {
        std::lock_guard<std::mutex> lock(Mutex);
        return static_cast<size_t>(std::count(Names.begin(), Names.end(), name));
    }
};

} // namespace

TEST(AssetManagerReadQueue, ALoadOfAParserWithoutDecodeInputsReadsOnTheReadQueue) {
    // The probe's parser names no decode inputs, so its load reads the file on the manager's read queue.
    const auto root = TestUtils::MakeUniqueTempDirectory("asset_manager_read_queue_chain");
    std::filesystem::create_directories(root / "Assets");
    {
        std::ofstream file(root / "Assets" / "probe.bin", std::ios::binary);
        file << "probe payload";
    }

    JobSystem::WorkStealingThreadPool queuePool(2);
    FileSystem::FileReadQueue readQueue{queuePool};
    ReadQueueRecord record;
    {
        AssetManager assets;
        ASSERT_TRUE(assets.Initialize(root / "Assets", &readQueue, root / "AssetDatabase.assetdb",
                                      root / ".Cache" / "AssetDatabase"));
        assets.WaitForStartupScan();
        auto probe = std::make_shared<PoolProbeParser>(&queuePool, &queuePool);
        ASSERT_TRUE(assets.GetParserRegistry().RegisterParser(probe, probe->GetPriority()));
        const GUID guid = assets.ResolveAssetGuid("probe.bin");
        ASSERT_FALSE(guid.IsNull());
        record.Watch(readQueue);

        AssetFuture future = assets.LoadAssetAsync(guid, AssetLoadPriority::High);
        ASSERT_EQ(future.wait_for(kProbeTimeout), std::future_status::ready) << "the load did not finish";
        EXPECT_TRUE(probe->Entered.load(std::memory_order_acquire)) << "the load never reached the decode";
        EXPECT_EQ(record.Count("probe.bin"), 1u) << "the load did not read its file once on the read queue";
        assets.Shutdown();
    }
    readQueue.SetBeforeReadHookForTests({});
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(AssetManagerReadQueue, ShutdownTakesBackLoadsNotStartedAndTheirFuturesHoldNull) {
    // Every worker is held, so no chain step of the loads can run. Shutdown takes the loads back:
    // it returns, every future holds null, and no decode starts after the workers are let go.
    constexpr int kLoads = 3;
    constexpr size_t kWorkers = 2;
    const auto root = TestUtils::MakeUniqueTempDirectory("asset_manager_shutdown_take_back");
    std::filesystem::create_directories(root / "Assets");
    for (int i = 0; i < kLoads; ++i)
        std::ofstream(root / "Assets" / ("held_" + std::to_string(i) + ".bin"), std::ios::binary) << "held payload";

    JobSystem::WorkStealingThreadPool queuePool(kWorkers);
    FileSystem::FileReadQueue readQueue{queuePool};
    std::promise<void> releaseWorkers;
    const std::shared_future<void> workersReleased = releaseWorkers.get_future().share();
    bool shutdownReturned = false;
    std::vector<std::future_status> statesAtReturn;
    std::vector<bool> nullAtReturn;
    std::shared_ptr<PoolProbeParser> probe;
    {
        AssetManager assets;
        ASSERT_TRUE(assets.Initialize(root / "Assets", &readQueue, root / "AssetDatabase.assetdb",
                                      root / ".Cache" / "AssetDatabase"));
        assets.WaitForStartupScan();
        probe = std::make_shared<PoolProbeParser>(&queuePool, &queuePool);
        ASSERT_TRUE(assets.GetParserRegistry().RegisterParser(probe, probe->GetPriority()));

        auto heldWorkers = std::make_shared<std::atomic<size_t>>(0);
        for (size_t i = 0; i < kWorkers; ++i)
            queuePool.EnqueueWork([heldWorkers, workersReleased] {
                heldWorkers->fetch_add(1);
                workersReleased.wait_for(kProbeTimeout);
            });
        const auto deadline = std::chrono::steady_clock::now() + kProbeTimeout;
        while (heldWorkers->load() < kWorkers && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ASSERT_EQ(heldWorkers->load(), kWorkers) << "the pool's workers were not all held";

        std::vector<AssetFuture> futures;
        for (int i = 0; i < kLoads; ++i) {
            const GUID guid = assets.ResolveAssetGuid("held_" + std::to_string(i) + ".bin");
            ASSERT_FALSE(guid.IsNull());
            futures.push_back(assets.LoadAssetAsync(guid, AssetLoadPriority::Normal));
        }

        std::promise<void> returnedPromise;
        std::future<void> returned = returnedPromise.get_future();
        std::thread shutdown([&assets, &returnedPromise] {
            assets.Shutdown();
            returnedPromise.set_value();
        });
        shutdownReturned = returned.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        if (shutdownReturned) {
            for (AssetFuture& future : futures) {
                statesAtReturn.push_back(future.wait_for(std::chrono::milliseconds(0)));
                nullAtReturn.push_back(statesAtReturn.back() == std::future_status::ready && future.get() == nullptr);
            }
        }
        releaseWorkers.set_value();
        shutdown.join();
    }

    EXPECT_TRUE(shutdownReturned) << "Shutdown waited for loads whose steps could not run";
    for (size_t i = 0; i < statesAtReturn.size(); ++i) {
        EXPECT_EQ(statesAtReturn[i], std::future_status::ready) << "load " << i << " not resolved by Shutdown";
        EXPECT_TRUE(nullAtReturn[i]) << "load " << i << " holds an asset";
    }
    EXPECT_FALSE(probe->Entered.load(std::memory_order_acquire)) << "a decode ran after Shutdown took its load back";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

TEST(AssetManagerReadQueue, ShutdownReturnsOnlyAfterTheLoadCallbacksRan) {
    // The load resolves its promise, then its callback waits at a gate on a worker. Shutdown on another
    // thread does not return while the callback waits, and returns after the callback is done.
    constexpr auto kHeldWindow = std::chrono::seconds(1);
    const auto root = TestUtils::MakeUniqueTempDirectory("asset_manager_shutdown_waits_for_callbacks");
    std::filesystem::create_directories(root / "Assets");
    std::ofstream(root / "Assets" / "probe.bin", std::ios::binary) << "probe payload";

    JobSystem::WorkStealingThreadPool queuePool(2);
    FileSystem::FileReadQueue readQueue{queuePool};
    std::promise<void> callbackEntered;
    std::future<void> entered = callbackEntered.get_future();
    std::promise<void> openGate;
    const std::shared_future<void> gate = openGate.get_future().share();
    std::atomic<bool> callbackDone{false};
    bool returnedWhileHeld = false;
    bool callbackDoneAtReturn = false;
    {
        AssetManager assets;
        ASSERT_TRUE(assets.Initialize(root / "Assets", &readQueue, root / "AssetDatabase.assetdb",
                                      root / ".Cache" / "AssetDatabase"));
        assets.WaitForStartupScan();
        auto probe = std::make_shared<PoolProbeParser>(&queuePool, &queuePool);
        ASSERT_TRUE(assets.GetParserRegistry().RegisterParser(probe, probe->GetPriority()));
        const GUID guid = assets.ResolveAssetGuid("probe.bin");
        ASSERT_FALSE(guid.IsNull());

        // The workers are held until the callback is registered, so the callback runs on a worker.
        std::optional<Tests::HeldWorkers> workers(std::in_place, queuePool);
        assets.LoadAsset(
            guid,
            [&callbackEntered, gate, &callbackDone](Result<SharedPtr<Asset>, AssetError>) {
                callbackEntered.set_value();
                gate.wait_for(kProbeTimeout);
                callbackDone.store(true, std::memory_order_release);
            },
            AssetLoadPriority::High);
        workers.reset();
        ASSERT_EQ(entered.wait_for(kProbeTimeout), std::future_status::ready) << "the load callback did not run";

        std::promise<void> returnedPromise;
        std::future<void> returned = returnedPromise.get_future();
        std::thread shutdown([&assets, &returnedPromise, &callbackDone, &callbackDoneAtReturn] {
            assets.Shutdown();
            callbackDoneAtReturn = callbackDone.load(std::memory_order_acquire);
            returnedPromise.set_value();
        });
        returnedWhileHeld = returned.wait_for(kHeldWindow) == std::future_status::ready;
        openGate.set_value();
        shutdown.join();
    }

    EXPECT_FALSE(returnedWhileHeld) << "Shutdown returned while a load callback was still running";
    EXPECT_TRUE(callbackDoneAtReturn) << "Shutdown returned before the load callback was done";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
}

namespace {

// Records the thread and the job lane of each decode by file name. The decode of outer.bin loads inner.bin and waits
// for it.
class CallerProbeParser : public AssetParser {
public:
    AssetType GetAssetType() const override { return AssetType::Unknown; }
    std::vector<std::string> GetSupportedExtensions() const override { return {".bin"}; }
    int GetPriority() const override { return 1000; }
    std::string GetName() const override { return "CallerProbeParser"; }

    AssetParseResult Parse(const AssetMetadata& metadata, AssetManager& assetManager) override {
        const std::string name = metadata.Path.OnDisk().filename().string();
#if GE_DEBUG_INSTRUMENTATION
        if (Memory::Detail::IsFrameJoined())
            FrameJoinedDecodes.fetch_add(1);
#endif
        {
            const char* lane = JobSystem::WorkStealingThreadPool::GetCurrentJobForTests();
            std::lock_guard<std::mutex> lock(Mutex);
            Threads.emplace(name, std::this_thread::get_id());
            Order.push_back(name + " " + (lane ? lane : "no job"));
        }
        if (name == "outer.bin")
            GotInner.store(assetManager.LoadAssetAsync(Inner, AssetLoadPriority::Normal).get() != nullptr);
        return m_Inner.Parse(metadata, assetManager);
    }

    // The number of decodes of `name`, and whether `thread` ran each.
    size_t DecodesOn(const std::string& name, std::thread::id thread) {
        std::lock_guard<std::mutex> lock(Mutex);
        const auto [first, last] = Threads.equal_range(name);
        return static_cast<size_t>(std::count_if(first, last, [thread](const auto& entry) { return entry.second == thread; }));
    }

    // The name and the lane of each decode, in the order they started.
    std::vector<std::string> DecodesInOrder() {
        std::lock_guard<std::mutex> lock(Mutex);
        return Order;
    }

    GUID Inner;
    std::atomic<bool> GotInner{false};
    std::atomic<int> FrameJoinedDecodes{0}; // decodes that could take frame memory
    std::mutex Mutex;
    std::multimap<std::string, std::thread::id> Threads;
    std::vector<std::string> Order;

private:
    BinaryAssetParser m_Inner;
};

// A manager on a pool of its own whose workers a test holds, with the files a test names.
struct BlockedCallerFixture {
    std::filesystem::path Root;
    JobSystem::WorkStealingThreadPool Pool;
    FileSystem::FileReadQueue Reads{Pool};
    std::shared_ptr<CallerProbeParser> Parser = std::make_shared<CallerProbeParser>();
    AssetManager Assets;

    BlockedCallerFixture(const char* name, size_t workers, std::initializer_list<const char*> files)
        : Root(TestUtils::MakeUniqueTempDirectory(name)), Pool(workers) {
        std::filesystem::create_directories(Root / "Assets");
        for (const char* file : files)
            std::ofstream(Root / "Assets" / file, std::ios::binary) << file;
        EXPECT_TRUE(Assets.Initialize(Root / "Assets", &Reads, Root / "AssetDatabase.assetdb",
                                      Root / ".Cache" / "AssetDatabase"));
        Assets.WaitForStartupScan();
        EXPECT_TRUE(Assets.GetParserRegistry().RegisterParser(Parser, Parser->GetPriority()));
    }
    ~BlockedCallerFixture() {
        Assets.Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(Root, ec);
    }
};

// LoadAssetAsync(guid).get() on a thread of its own. A test whose call does not return fails, and leaves the fixture
// to the threads that still wait for the load: the fixture's teardown would wait for them.
struct BlockedCaller {
    std::shared_future<SharedPtr<Asset>> Returned;
    std::thread Thread;
    std::thread::id Id;

    BlockedCaller(AssetManager& assets, const GUID& guid) {
        std::promise<SharedPtr<Asset>> returned;
        Returned = returned.get_future().share();
        Thread = std::thread([&assets, guid, returned = std::move(returned)]() mutable {
            returned.set_value(assets.LoadAssetAsync(guid, AssetLoadPriority::High).get());
        });
        Id = Thread.get_id();
    }
    ~BlockedCaller() {
        if (Returned.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            Thread.join();
        else
            Thread.detach();
    }

    bool ReturnsInTime() const { return Returned.wait_for(kProbeTimeout) == std::future_status::ready; }
};

} // namespace

// A thread that must have an asset now runs the load itself when no worker can: a load that another request queued
// at a lower priority, and a load that its decode needs.
TEST(AssetManagerBlockedCaller, RunsAQueuedLoadAndTheLoadItNeedsOnItsOwnThread) {
    auto fixture = std::make_unique<BlockedCallerFixture>("asset_blocked_caller", 2,
                                                          std::initializer_list<const char*>{"outer.bin", "inner.bin"});
    fixture->Parser->Inner = fixture->Assets.ResolveAssetGuid("inner.bin");
    const GUID outer = fixture->Assets.ResolveAssetGuid("outer.bin");
    ASSERT_FALSE(outer.IsNull());

    std::optional<Tests::HeldWorkers> workers(std::in_place, fixture->Pool);
    AssetFuture queued = fixture->Assets.LoadAssetAsync(outer, AssetLoadPriority::Low);
    BlockedCaller blocked(fixture->Assets, outer);
    const bool returnedWhileHeld = blocked.ReturnsInTime();
    workers.reset();
    if (!returnedWhileHeld)
        (void)fixture.release();
    ASSERT_TRUE(returnedWhileHeld) << "the caller waited for a worker";
    EXPECT_NE(blocked.Returned.get(), nullptr);
    ASSERT_EQ(queued.wait_for(kProbeTimeout), std::future_status::ready) << "the request that queued the load never ended";
    EXPECT_NE(queued.get(), nullptr) << "the request that queued the load got no asset";
    EXPECT_TRUE(fixture->Parser->GotInner.load()) << "the decode did not get the asset it loads";
    EXPECT_EQ(fixture->Parser->DecodesOn("outer.bin", blocked.Id), 1u);
    EXPECT_EQ(fixture->Parser->DecodesOn("inner.bin", blocked.Id), 1u);
}

#if GE_DEBUG_INSTRUMENTATION
// A decode on the frame's thread makes an asset that outlives the frame, so it is no part of the frame, as in a job:
// the check of FrameMemory then finds a decode that takes frame memory.
TEST(AssetManagerBlockedCaller, ADecodeOnTheFrameThreadIsNoPartOfTheFrame) {
    BlockedCallerFixture fixture("asset_blocked_frame", 2, {"frame.bin"});
    const GUID guid = fixture.Assets.ResolveAssetGuid("frame.bin");
    ASSERT_FALSE(guid.IsNull());
    const Memory::Detail::FrameJoinedScope frame(true);
    EXPECT_TRUE(Tests::EndsWithEveryWorkerHeld(fixture.Pool, [&] {
        EXPECT_NE(fixture.Assets.LoadAssetAsync(guid, AssetLoadPriority::High).get(), nullptr);
    }));
    EXPECT_EQ(fixture.Parser->DecodesOn("frame.bin", std::this_thread::get_id()), 1u);
    EXPECT_EQ(fixture.Parser->FrameJoinedDecodes.load(), 0) << "the decode ran as a part of the frame";
    EXPECT_TRUE(Memory::Detail::IsFrameJoined()) << "the call took the frame's thread out of the frame";
}
#endif

// A job that waits for a load on the pool's one worker runs it there: nothing else could.
TEST(AssetManagerBlockedCaller, AJobOnTheOnlyWorkerGetsItsLoad) {
    // Leaked when the worker never comes back: the pool's shutdown joins it.
    auto fixture = std::make_unique<BlockedCallerFixture>("asset_blocked_worker", 1, std::initializer_list<const char*>{"job.bin"});
    const GUID guid = fixture->Assets.ResolveAssetGuid("job.bin");
    ASSERT_FALSE(guid.IsNull());
    auto got = std::make_shared<std::promise<bool>>();
    std::future<bool> done = got->get_future();
    fixture->Pool.EnqueueWork([&assets = fixture->Assets, guid, got] {
        got->set_value(assets.LoadAssetAsync(guid, AssetLoadPriority::Normal).get() != nullptr);
    });
    const bool ended = done.wait_for(kProbeTimeout) == std::future_status::ready;
    if (!ended)
        (void)fixture.release();
    ASSERT_TRUE(ended) << "the job waited for a load that only its own worker could run";
    EXPECT_TRUE(done.get());
}

// The callback of another request for the same asset runs in a job, not on the blocked caller: the caller can hold
// a lock that the callback takes.
TEST(AssetManagerBlockedCaller, RunsNoCallbackOfAnotherRequest) {
    auto fixture = std::make_unique<BlockedCallerFixture>("asset_blocked_callback", 2,
                                                          std::initializer_list<const char*>{"shared.bin"});
    const GUID guid = fixture->Assets.ResolveAssetGuid("shared.bin");
    ASSERT_FALSE(guid.IsNull());
    auto calledOn = std::make_shared<std::promise<std::thread::id>>();
    std::future<std::thread::id> called = calledOn->get_future();

    std::optional<Tests::HeldWorkers> workers(std::in_place, fixture->Pool);
    fixture->Assets.LoadAsset(guid, [calledOn](Result<SharedPtr<Asset>, AssetError> result) {
        calledOn->set_value(result.IsOk() && result.Value() ? std::this_thread::get_id() : std::thread::id());
    }, AssetLoadPriority::Normal);
    BlockedCaller blocked(fixture->Assets, guid);
    const bool returnedWhileHeld = blocked.ReturnsInTime();
    const bool calledWhileHeld = called.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    workers.reset();
    if (!returnedWhileHeld)
        (void)fixture.release();
    ASSERT_TRUE(returnedWhileHeld) << "the caller waited for a worker";
    EXPECT_NE(blocked.Returned.get(), nullptr);
    EXPECT_FALSE(calledWhileHeld) << "the callback did not wait for a worker";
    ASSERT_EQ(called.wait_for(kProbeTimeout), std::future_status::ready) << "the callback never ran";
    const std::thread::id thread = called.get();
    EXPECT_NE(thread, std::thread::id()) << "the callback got no asset";
    EXPECT_NE(thread, blocked.Id) << "the blocked caller ran the callback";
}

namespace {

// The two forms of a request: LoadAssetAsync returns a future, LoadAsset takes a callback.
enum class RequestForm { Future, Callback };

// Loads first.bin, second.bin and third.bin at `loaded` with every worker held: the first has the one decode slot, the
// others wait for it. Then requests each file of `joined` again at `requested`, lets the workers go and returns the
// decodes in their order, each with its lane.
std::vector<std::string> DecodesAfterAJoin(AssetLoadPriority loaded, std::initializer_list<const char*> joined,
                                           AssetLoadPriority requested, RequestForm form = RequestForm::Future) {
    const std::initializer_list<const char*> files = {"first.bin", "second.bin", "third.bin"};
    BlockedCallerFixture fixture("asset_joined_load", 2, files);
    std::map<std::string, GUID> guids;
    for (const char* file : files)
        guids[file] = fixture.Assets.ResolveAssetGuid(file);
    std::vector<AssetFuture> futures;
    {
        const Tests::HeldWorkers workers(fixture.Pool);
        for (const char* file : files)
            futures.push_back(fixture.Assets.LoadAssetAsync(guids[file], loaded));
        for (const char* file : joined) {
            if (form == RequestForm::Future)
                futures.push_back(fixture.Assets.LoadAssetAsync(guids[file], requested));
            else
                (void)fixture.Assets.LoadAsset(guids[file], [](Result<SharedPtr<Asset>, AssetError>) {}, requested);
        }
    }
    for (AssetFuture& future : futures)
        EXPECT_EQ(future.wait_for(kProbeTimeout), std::future_status::ready) << "a load did not end";
    return fixture.Parser->DecodesInOrder();
}

} // namespace

// A request that joins a load at a higher priority raises the load. While the load waits for a decode slot, it goes
// ahead of the loads that keep the lower priority, and its decode runs in the lane of the new one.
TEST(AssetManagerJoinedLoad, ARaisedLoadThatWaitsForASlotGoesAheadOfTheLowerLoads) {
    const std::vector<std::string> expected{"first.bin Background", "third.bin Awaited", "second.bin Background"};
    EXPECT_EQ(DecodesAfterAJoin(AssetLoadPriority::Low, {"third.bin"}, AssetLoadPriority::Awaited), expected);
    EXPECT_EQ(DecodesAfterAJoin(AssetLoadPriority::Low, {"third.bin"}, AssetLoadPriority::Awaited, RequestForm::Callback),
              expected);
}

// A load that has its slot runs already, and only its first job waits in the Background lane.
TEST(AssetManagerJoinedLoad, ARaisedLoadThatHasItsSlotDecodesInTheAwaitedLane) {
    EXPECT_EQ(DecodesAfterAJoin(AssetLoadPriority::Low, {"first.bin"}, AssetLoadPriority::Awaited),
              (std::vector<std::string>{"first.bin Awaited", "second.bin Background", "third.bin Background"}));
}

TEST(AssetManagerJoinedLoad, RaisedLoadsStartInTheOrderInWhichTheyWereRaised) {
    EXPECT_EQ(DecodesAfterAJoin(AssetLoadPriority::Normal, {"third.bin", "second.bin"}, AssetLoadPriority::High),
              (std::vector<std::string>{"first.bin Background", "third.bin Background", "second.bin Background"}));
}

TEST(AssetManagerJoinedLoad, ALowerRequestThatJoinsDoesNotLowerTheLoad) {
    EXPECT_EQ(DecodesAfterAJoin(AssetLoadPriority::Awaited, {"second.bin"}, AssetLoadPriority::Low),
              (std::vector<std::string>{"first.bin Awaited", "second.bin Awaited", "third.bin Awaited"}));
}

TEST_F(AssetLoadPipelineTest, TexturesAndGltfModelsReadOnTheReadQueue) {
    // A texture's load and a glTF's load name their reads as steps on the read queue: the glTF, its buffer
    // file too. The glTF has no buffer file: its load fails after its reads.
    std::ofstream(testDir / "reader_model.gltf", std::ios::binary) << R"({
      "asset": { "version": "2.0" },
      "buffers": [ { "byteLength": 36, "uri": "reader_model.bin" } ]
    })";
    ReadQueueRecord record;
    record.Watch(*readQueue);

    EXPECT_TRUE(LoadByPath(testDir / "small_texture.png").has_value()) << "the texture load did not end";
    EXPECT_TRUE(LoadByPath(testDir / "reader_model.gltf").has_value()) << "the glTF load did not end";
    EXPECT_GE(record.Count("small_texture.png"), 1u) << "the texture did not read on the read queue";
    EXPECT_GE(record.Count("reader_model.gltf"), 1u) << "the glTF did not read on the read queue";
    EXPECT_GE(record.Count("reader_model.bin"), 1u) << "the glTF's buffer file did not read on the read queue";
    readQueue->SetBeforeReadHookForTests({});
}
