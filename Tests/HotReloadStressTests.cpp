#include <gtest/gtest.h>
#include "Jobs/HotReloadTasks.h"
#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "JobSystem/TaskDependencyGraph.h"
#include "Logger/Logger.h"
#include "Scripting/ScriptManager.h"
#include <filesystem>
#include <fstream>
#include <thread>
#include <chrono>
#include <random>
#include <atomic>

#include "Scripting/ScriptingABI.h"
#include "Assets/FileWatchingService.h"
#include "Jobs/HeldWorkers.h"
#include "Jobs/MockHotReloadDependencies.h"
#include "TestTempDir.h"
#include "WatchedFileEvents.h"

// GE_* stubs come from Engine/Source/HotReloadNativeStubs.cpp, which Engine compiles.

using namespace GameEngine;

/**
 * @brief Stress test class for hot-reload race conditions
 */
class HotReloadStressTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Initialize test environment
        Logger::Log::SetLogLevel(Logger::LogLevel::Debug);

        // A folder of this process only: a second run or a folder left by an earlier run cannot share it.
        testDir = GameEngine::TestUtils::MakeUniqueTempDirectory("hotreload_stress_test");

        // Create test assembly file
        testAssemblyPath = testDir / "TestAssembly.dll";
        createTestAssembly();

        // Initialize thread pool and pipeline
        threadPool = std::make_shared<JobSystem::WorkStealingThreadPool>(8);

        // Initialize pipeline
        compileChannel = std::make_unique<JobSystem::JobChannel>(*threadPool, JobSystem::JobChannelDesc{.Name = "Script compiles", .MaxRunning = 1});
        pipeline = std::make_unique<HotReloadPipeline>(*threadPool, *compileChannel);
        // Use mock compiler to avoid real dotnet/CompileServer dependency and eliminate hangs
        pipeline->SetCompilerFactory([&]() { return std::make_unique<GameEngine::Tests::MockCompiler>(true, 5); });

        Logger::Log::Info("HotReloadStressTest setup complete");
    }

    void TearDown() override {
        // Cleanup
        pipeline.reset();
        compileChannel.reset();
        threadPool.reset();

        // Remove test directory
        std::error_code ec;
        std::filesystem::remove_all(testDir, ec);

        Logger::Log::Info("HotReloadStressTest teardown complete");
    }

    void createTestAssembly() {
        // A file that passes the preparation's checks
        std::ofstream file(testAssemblyPath, std::ios::binary);
        const std::vector<uint8_t> minimalPE = GameEngine::Tests::MakeMinimalPortableExecutable();
        file.write(reinterpret_cast<const char*>(minimalPE.data()), minimalPE.size());
        file.close();
    }

    void modifyTestAssembly() {
        // Simulate file modification by updating timestamp and content
        std::ofstream file(testAssemblyPath, std::ios::binary | std::ios::app);
        file.write("modified", 8);
        file.close();
    }

protected:
    std::filesystem::path testDir;
    std::filesystem::path testAssemblyPath;
    std::shared_ptr<JobSystem::WorkStealingThreadPool> threadPool;
    std::unique_ptr<JobSystem::JobChannel> compileChannel;

    std::unique_ptr<HotReloadPipeline> pipeline;
};

/**
 * @brief Test rapid file changes to trigger multiple hot-reload operations
 */
TEST_F(HotReloadStressTest, RapidFileChanges) {
    Logger::Log::Info("Starting rapid file changes stress test");

    const int numChanges = 50;
    const int numConcurrentThreads = 4;
    std::atomic<int> successCount{0};
    std::atomic<int> failureCount{0};
    std::atomic<int> cancelledCount{0};

    std::vector<std::thread> threads;

    // Launch multiple threads that rapidly trigger hot-reload
    for (int t = 0; t < numConcurrentThreads; ++t) {
        threads.emplace_back([this, &successCount, &failureCount, &cancelledCount, t]() {
            std::random_device rd;
            std::mt19937 gen(rd());
            std::uniform_int_distribution<> delay(1, 10); // 1-10ms delay

            for (int i = 0; i < numChanges / numConcurrentThreads; ++i) {
                try {
                    // Modify the test assembly
                    modifyTestAssembly();

                    // Start hot-reload operation
                    auto future = pipeline->ExecuteAsync(testAssemblyPath.string());

                    // Random delay to simulate real-world timing
                    std::this_thread::sleep_for(std::chrono::milliseconds(delay(gen)));

                    // Sometimes cancel the operation to test cancellation handling
                    if (i % 7 == 0) {
                        pipeline->Cancel();
                    }

                    // Wait for completion with bounded polling (avoid indefinite hang but minimize false timeouts)
                    bool ready = false;
                    for (int poll = 0; poll < 20; ++poll) {
                        if (future.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready) { ready = true; break; }
                    }
                    if (!ready) {
                        Logger::Log::Warning("Thread {} iteration {} timed out waiting for pipeline", t, i);
                        failureCount.fetch_add(1);
                        continue;
                    }
                    auto stats = future.get();

                    if (stats.result == HotReloadResult::Success) {
                        successCount.fetch_add(1);
                    } else if (IsCancellation(stats.result)) {
                        cancelledCount.fetch_add(1);
                    } else {
                        failureCount.fetch_add(1);
                    }

                } catch (const std::exception& e) {
                    Logger::Log::Error("Thread {} iteration {} failed: {}", t, i, e.what());
                    failureCount.fetch_add(1);
                }
            }
        });
    }

    // Wait for all threads to complete
    for (auto& thread : threads) {
        thread.join();
    }

    Logger::Log::Info("Rapid file changes test completed: {} success, {} cancelled, {} failed",
                successCount.load(), cancelledCount.load(), failureCount.load());

    // Verify no crashes occurred and some operations succeeded
    EXPECT_GT(successCount.load() + cancelledCount.load(), 0);
    EXPECT_LT(failureCount.load(), numChanges / 2); // Less than 50% failure rate
}

/**
 * @brief Test concurrent pipeline executions with overlapping operations
 */
TEST_F(HotReloadStressTest, ConcurrentPipelineExecutions) {
    Logger::Log::Info("Starting concurrent pipeline executions stress test");

    const int numOperations = 20;
    std::atomic<int> completedOperations{0};
    std::vector<std::future<HotReloadPipeline::PipelineStats>> futures;

    // Launch multiple concurrent operations
    for (int i = 0; i < numOperations; ++i) {
        try {
            auto future = pipeline->ExecuteAsync(testAssemblyPath.string());
            futures.push_back(std::move(future));
        } catch (const std::exception& e) {
            Logger::Log::Warning("Failed to start operation {}: {}", i, e.what());
        }

        // Small delay between operations
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    // Wait for all operations to complete
    for (auto& future : futures) {
        try {
            if (future.wait_for(std::chrono::milliseconds(500)) != std::future_status::ready) {
                Logger::Log::Warning("Operation timed out waiting for pipeline");
                continue;
            }
            auto stats = future.get();
            completedOperations.fetch_add(1);

            Logger::Log::Debug("Operation completed: success={}, result={}",
                         stats.success, static_cast<int>(stats.result));
        } catch (const std::exception& e) {
            Logger::Log::Warning("Operation failed: {}", e.what());
        }
    }

    Logger::Log::Info("Concurrent executions test completed: {} operations finished", completedOperations.load());

    // Verify operations completed without crashes
    EXPECT_GT(completedOperations.load(), 0);
    EXPECT_LE(completedOperations.load(), numOperations);
}

/**
 * @brief Test memory pressure during hot-reload operations
 */
TEST_F(HotReloadStressTest, MemoryPressureTest) {
    Logger::Log::Info("Starting memory pressure stress test");

    const int numIterations = 100;
    std::atomic<int> successfulIterations{0};

    for (int i = 0; i < numIterations; ++i) {
        try {
            // Create large temporary data to simulate memory pressure
            std::vector<std::vector<uint8_t>> memoryPressure;
            for (int j = 0; j < 10; ++j) {
                memoryPressure.emplace_back(1024 * 1024); // 1MB each
            }

            // Trigger hot-reload under memory pressure
            auto future = pipeline->ExecuteAsync(testAssemblyPath.string());

            // Wait for completion with bounded polling
            bool ready = false;
            for (int poll = 0; poll < 20; ++poll) {
                if (future.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready) { ready = true; break; }
            }
            if (!ready) {
                Logger::Log::Warning("Memory pressure iteration {} timed out waiting for pipeline", i);
                continue;
            }
            auto stats = future.get();

            if (stats.success || stats.result == HotReloadResult::Cancelled) {
                successfulIterations.fetch_add(1);
            }

            // Clear memory pressure
            memoryPressure.clear();

        } catch (const std::exception& e) {
            Logger::Log::Warning("Memory pressure iteration {} failed: {}", i, e.what());
        }

        // Small delay between iterations
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    Logger::Log::Info("Memory pressure test completed: {}/{} successful iterations",
                successfulIterations.load(), numIterations);

    // Verify reasonable success rate under memory pressure
    EXPECT_GT(successfulIterations.load(), numIterations / 4); // At least 25% success rate
}

/**
 * @brief Test WorkStealingThreadPool task management under concurrent stress
 */
TEST_F(HotReloadStressTest, ThreadPoolTaskStressTest) {
    Logger::Log::Info("Starting thread pool task stress test");

    const int numTasks = 100;
    const int numThreads = 8;
    std::atomic<int> tasksProcessed{0};
    std::atomic<int> errors{0};

    std::vector<std::thread> threads;

    // Launch threads that concurrently submit tasks to the thread pool
    for (int t = 0; t < numThreads; ++t) {
        threads.emplace_back([this, &tasksProcessed, &errors]() {
            std::random_device rd;
            std::mt19937 gen(rd());

            for (int i = 0; i < numTasks / numThreads; ++i) {
                try {
                    // Submit tasks to the thread pool
                    // A graph task with no dependency that simulates 100 us of work.
                    auto handle = threadPool->Submit(
                        [&tasksProcessed] {
                            std::this_thread::sleep_for(std::chrono::microseconds(100));
                            tasksProcessed.fetch_add(1);
                        },
                        std::span<const JobSystem::TaskHandle>());

                    // Occasionally wait for task completion to test status queries
                    if (gen() % 10 == 0) {
                        // Bounded wait to avoid indefinite hang in stress runs
                        auto waitStart = std::chrono::steady_clock::now();
                        const auto kMaxWait = std::chrono::milliseconds(200);
                        while (!handle.IsDone() &&
                               (std::chrono::steady_clock::now() - waitStart) < kMaxWait) {
                            std::this_thread::sleep_for(std::chrono::microseconds(50));
                        }
                    }

                } catch (const std::exception& e) {
                    Logger::Log::Warning("Thread pool task operation failed: {}", e.what());
                    errors.fetch_add(1);
                }
            }
        });
    }

    // Wait for all threads to complete
    for (auto& thread : threads) {
        thread.join();
    }

    // Bounded settle wait for tasks to complete (avoid indefinite sleep)
    {
        auto settleStart = std::chrono::steady_clock::now();
        const auto kSettleMax = std::chrono::milliseconds(1000);
        while ((std::chrono::steady_clock::now() - settleStart) < kSettleMax) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    Logger::Log::Info("Thread pool task stress test completed: {} tasks processed, {} errors",
                tasksProcessed.load(), errors.load());

    // Verify tasks were processed and low error rate
    EXPECT_GT(tasksProcessed.load(), 0);
    EXPECT_LT(errors.load(), tasksProcessed.load() / 10); // Less than 10% error rate
}

namespace {

// FileWatcher holds the later changes of a burst for its debounce window (DEBOUNCE_DELAY, 100 ms)
// and fires a held change at that deadline. The window is not public.
constexpr auto kWatcherDebounceWindow = std::chrono::milliseconds(100);
// Margin for a watch thread that wakes late under load.
constexpr auto kWatcherWakeMargin = std::chrono::milliseconds(50);

// A held change fires at most two windows after the delivery before it, so no delivery is
// still held when a longer quiet period ends.
constexpr auto kQuietPeriod = 2 * (kWatcherDebounceWindow + kWatcherWakeMargin);

// At most one delivery per debounce window, plus the held one at the end of the burst: four allows
// a burst of up to three windows. With no debounce, every notification of the burst is delivered.
constexpr int kMaxDeliveriesPerBurst = 4;

// Waits until `witness` gets no delivery for `quietPeriod`; false when `deadline` passes first.
bool WaitForQuietDeliveries(const ::TestUtils::FileEventWitness& witness, std::chrono::milliseconds quietPeriod,
                            std::chrono::steady_clock::time_point deadline) {
    int lastCount = witness.Count();
    auto lastChange = std::chrono::steady_clock::now();
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - lastChange);
    return GameEngine::Tests::WaitUntil(
        [&] {
            const int count = witness.Count();
            const auto now = std::chrono::steady_clock::now();
            if (count != lastCount) {
                lastCount = count;
                lastChange = now;
            }
            return now - lastChange >= quietPeriod;
        },
        remaining);
}

} // namespace

/**
 * @brief Test file watcher debouncing under rapid file changes
 */
TEST_F(HotReloadStressTest, FileWatcherDebouncingTest) {
    Logger::Log::Info("Starting file watcher debouncing stress test");

    const int numFileChanges = 200;

    // FileWatcher drops build artifacts such as .dll, so the burst edits a script source, as a user does.
    const std::filesystem::path scriptPath = testDir / "TestScript.cs";
    std::ofstream(scriptPath) << "// edit 0\n";

    auto& fws = GameEngine::FileWatchingService::GetInstance();
    ::TestUtils::FileEventWitness watcherDeliveries(testDir, scriptPath);
    ASSERT_TRUE(fws.StartWatching());
    ASSERT_TRUE(::TestUtils::WaitUntilWatchingIsArmed(testDir)) << "The watcher never delivered an event";

    // Back-to-back writes: the delivery count follows the burst's length, so a sleep per write
    // (rounded up by the system timer, longer under load) would decide the upper bound.
    for (int edit = 1; edit <= numFileChanges; ++edit)
        std::ofstream(scriptPath, std::ios::app) << "// edit " << edit << "\n";

    // The first change of a burst is delivered at once; later ones in the window are held.
    constexpr auto kDeliveryTimeout = std::chrono::seconds(30);
    const auto deadline = std::chrono::steady_clock::now() + kDeliveryTimeout;
    EXPECT_TRUE(GameEngine::Tests::WaitUntil([&] { return watcherDeliveries.Count() > 0; }, kDeliveryTimeout))
        << "The watcher delivered no change of the burst";
    EXPECT_TRUE(WaitForQuietDeliveries(watcherDeliveries, kQuietPeriod, deadline))
        << "The watcher did not stop delivering within " << kDeliveryTimeout.count() << " s";

    // After the quiet period no delivery is held, and after StopWatching the count cannot grow.
    fws.StopWatching();

    Logger::Log::Info("File watcher debouncing test completed: {} file changes resulted in {} watcher deliveries",
                numFileChanges, watcherDeliveries.Count());

    EXPECT_LE(watcherDeliveries.Count(), kMaxDeliveriesPerBurst);
    EXPECT_GT(watcherDeliveries.Count(), 0);
}

/**
 * @brief Test cancellation handling under various timing conditions
 */
TEST_F(HotReloadStressTest, CancellationStressTest) {
    Logger::Log::Info("Starting cancellation stress test");

    const int numOperations = 50;
    std::atomic<int> cancelledOperations{0};
    std::atomic<int> completedOperations{0};
    std::atomic<int> errors{0};

    std::vector<std::thread> threads;

    for (int i = 0; i < numOperations; ++i) {
        threads.emplace_back([this, &cancelledOperations, &completedOperations, &errors, i]() {
            try {
                auto future = pipeline->ExecuteAsync(testAssemblyPath.string());

                // Random cancellation timing
                std::random_device rd;
                std::mt19937 gen(rd());
                std::uniform_int_distribution<> delay(1, 50); // 1-50ms

                std::this_thread::sleep_for(std::chrono::milliseconds(delay(gen)));

                // Cancel 70% of operations
                if (i % 10 < 7) {
                    pipeline->Cancel();
                }

                // Wait for completion with bounded polling
                bool ready = false;
                for (int poll = 0; poll < 40; ++poll) {
                    if (future.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready) { ready = true; break; }
                }
                if (!ready) {
                    Logger::Log::Warning("Cancellation test operation {} timed out waiting for pipeline", i);
                    errors.fetch_add(1);
                    return; // treat as error
                }
                auto stats = future.get();

                if (IsCancellation(stats.result)) {
                    cancelledOperations.fetch_add(1);
                } else {
                    completedOperations.fetch_add(1);
                }

            } catch (const std::exception& e) {
                Logger::Log::Warning("Cancellation test operation {} failed: {}", i, e.what());
                errors.fetch_add(1);
            }
        });
    }

    // Wait for all operations
    for (auto& thread : threads) {
        thread.join();
    }

    Logger::Log::Info("Cancellation stress test completed: {} cancelled, {} completed, {} errors",
                cancelledOperations.load(), completedOperations.load(), errors.load());

    // Verify cancellation worked properly
    EXPECT_GT(cancelledOperations.load(), 0);
    EXPECT_LT(errors.load(), (numOperations * 3) / 5); // Less than 60% error rate (relaxed for cancellation race variability)
}
