#include "Jobs/HotReloadTasks.h"
#include "Jobs/MockHotReloadDependencies.h"
#include "JobSystem/JobChannel.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "TestTempDir.h"
#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <numeric>
#include <string>
#include <thread>
#include <vector>
#include <gtest/gtest.h>

using namespace GameEngine;

namespace {
// The mock compile lasts longer than every submission bound in this file, so a submission that
// waits for the compile fails its bound.
constexpr std::chrono::milliseconds kMockCompileTime{50};
}

/**
 * @brief Bounds on the time that a hot-reload submission holds the calling thread, and on a whole run.
 */
class HotReloadPerformanceRegressionTest : public ::testing::Test {
protected:
    void SetUp() override {
        Logger::Log::SetLogLevel(Logger::LogLevel::Info);

        // No file is at this path. The preparation stage names its temporary file by it, so it holds the process id.
        m_AssemblyPath = "PerformanceTest_" + std::to_string(TestUtils::GetProcessIdForTests()) + ".dll";
    }

    void TearDown() override {
        Logger::Log::SetLogLevel(Logger::LogLevel::Debug);
    }

    // The compile and the assembly read are in-memory mocks that succeed: a real compile takes
    // seconds and depends on the machine. With no engine, the preparation loads no assembly and
    // the swap is a stand-in that reports 0 ms.
    static void UseMockCompileAndRead(HotReloadPipeline& pipeline) {
        pipeline.SetCompilerFactory(
            [] { return std::make_unique<Tests::MockCompiler>(true, static_cast<int>(kMockCompileTime.count())); });
        pipeline.SetAssemblyLoaderFactory([] { return std::make_unique<Tests::MockAssemblyLoader>(); });
    }

    std::string m_AssemblyPath;
};

/**
 * @brief Submitting a run does not hold the calling thread past the bound, and the run ends within its bound.
 */
TEST_F(HotReloadPerformanceRegressionTest, ZeroMainThreadBlockingRegression) {
    // The bounds leave room for the variance of the machine.
    const int MAX_MAIN_THREAD_BLOCKING_MS = 10;  // allow jitter
    const int MAX_TOTAL_COMPLETION_MS = 1500;    // upper bound on one whole run
    const int OPTIMAL_COMPLETION_MS = 200;       // warn if above optimal range

    Logger::Log::SetLogLevel(Logger::LogLevel::Error); // Minimize logging overhead

    auto threadPool = std::make_shared<JobSystem::WorkStealingThreadPool>(std::thread::hardware_concurrency());
    JobSystem::JobChannel compiles(*threadPool, JobSystem::JobChannelDesc{.Name = "Script compiles", .MaxRunning = 1});
    HotReloadPipeline pipeline(*threadPool, compiles);
    UseMockCompileAndRead(pipeline);

    // The first run of a process pays one-time start-up costs. Its submission
    // has the main-thread bound, and the other bounds apply to the next run.
    const auto warmUpStart = std::chrono::high_resolution_clock::now();
    auto warmUp = pipeline.ExecuteAsync(m_AssemblyPath);
    const auto warmUpBlocking = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::high_resolution_clock::now() - warmUpStart);
    EXPECT_LT(warmUpBlocking.count(), MAX_MAIN_THREAD_BLOCKING_MS) << "the first submission blocked the main thread";
    ASSERT_EQ(warmUp.wait_for(std::chrono::seconds(30)), std::future_status::ready) << "the warm-up run did not end";
    (void)warmUp.get();

    // Measure main thread blocking time
    auto mainThreadStart = std::chrono::high_resolution_clock::now();
    auto future = pipeline.ExecuteAsync(m_AssemblyPath);
    auto mainThreadEnd = std::chrono::high_resolution_clock::now();

    // Main thread blocking time (pipeline submission)
    auto mainThreadBlocking = std::chrono::duration_cast<std::chrono::milliseconds>(
        mainThreadEnd - mainThreadStart);

    // Wait for completion and measure total time
    auto totalStart = mainThreadStart;
    auto stats = future.get();
    auto totalEnd = std::chrono::high_resolution_clock::now();

    auto totalDuration = std::chrono::duration_cast<std::chrono::milliseconds>(
        totalEnd - totalStart);

    Logger::Log::SetLogLevel(Logger::LogLevel::Debug);

    // The bounds below apply to a run that compiled and swapped.
    ASSERT_TRUE(stats.success) << "the measured run failed: " << stats.errorMessage;

    // Sanity checks
    EXPECT_LT(mainThreadBlocking.count(), MAX_MAIN_THREAD_BLOCKING_MS)
        << "Main thread blocking exceeded relaxed threshold";
    EXPECT_LT(totalDuration.count(), MAX_TOTAL_COMPLETION_MS)
        << "Total completion time exceeded relaxed threshold";

    // Informational warnings
    if (totalDuration.count() > OPTIMAL_COMPLETION_MS) {
        Logger::Log::Warning("Performance degradation detected: {}ms (optimal: <{}ms)",
                       totalDuration.count(), OPTIMAL_COMPLETION_MS);
    }
}


/**
 * @brief Pipeline submission time regression test
 * 
 * Tests that pipeline submission stays under its bound and doesn't block
 * the main thread during task creation and dependency setup.
 */
TEST_F(HotReloadPerformanceRegressionTest, PipelineSubmissionPerformance) {
    const int MAX_SUBMISSION_MS = 10; // bounds the average submission; twice this bounds the worst one
    const int OPTIMAL_SUBMISSION_MS = 6; // Warn if above optimal
    
    Logger::Log::SetLogLevel(Logger::LogLevel::Error);

    auto threadPool = std::make_shared<JobSystem::WorkStealingThreadPool>(std::thread::hardware_concurrency());
    JobSystem::JobChannel compiles(*threadPool, JobSystem::JobChannelDesc{.Name = "Script compiles", .MaxRunning = 1});
    HotReloadPipeline pipeline(*threadPool, compiles);
    UseMockCompileAndRead(pipeline);
    
    // Measure multiple submissions for statistical accuracy
    std::vector<std::chrono::milliseconds> submissionTimes;
    const int NUM_TESTS = 10;
    
    for (int run = 0; run < NUM_TESTS; ++run) {
        auto start = std::chrono::high_resolution_clock::now();
        auto future = pipeline.ExecuteAsync(m_AssemblyPath);
        auto end = std::chrono::high_resolution_clock::now();
        
        auto submissionTime = std::chrono::duration_cast<std::chrono::milliseconds>(end - start);
        submissionTimes.push_back(submissionTime);
        
        // Wait for completion before next test
        const auto stats = future.get();
        ASSERT_TRUE(stats.success) << "run " << run << " failed: " << stats.errorMessage;
        
        // Brief pause between tests
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    
    Logger::Log::SetLogLevel(Logger::LogLevel::Debug);
    
    // Calculate statistics
    auto avgSubmission = std::accumulate(submissionTimes.begin(), submissionTimes.end(), 
                                        std::chrono::milliseconds(0)) / NUM_TESTS;
    auto maxSubmission = *std::max_element(submissionTimes.begin(), submissionTimes.end());
    
    Logger::Log::Info("🚀 Pipeline Submission Performance ({} tests):", NUM_TESTS);
    Logger::Log::Info("   Average submission: {}ms (target: <{}ms)", 
                 avgSubmission.count(), MAX_SUBMISSION_MS);
    Logger::Log::Info("   Maximum submission: {}ms", maxSubmission.count());
    
    // Regression detection
    EXPECT_LT(avgSubmission.count(), MAX_SUBMISSION_MS)
        << "Pipeline submission performance regression detected";
    
    EXPECT_LT(maxSubmission.count(), MAX_SUBMISSION_MS * 2)
        << "Pipeline submission worst-case performance regression detected";
    
    // Performance warnings
    if (avgSubmission.count() > OPTIMAL_SUBMISSION_MS) {
        Logger::Log::Warning("⚠️  Submission performance degradation: {}ms (optimal: 3-5ms)", 
                       avgSubmission.count());
    }
}
