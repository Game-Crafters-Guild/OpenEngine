// The GPU scene's add and remove path, measured: a manual microbenchmark of GPUScene::AddInstance
// and RemoveInstance on the CPU rows, at the row limit. Not a gate and not registered with CTest:
// build EngineRenderOptInTests and run this test by name with --gtest_also_run_disabled_tests and
// GE_RENDER_BENCH_JSON set to the report's path. It calls only what main also has, so the same file
// measures both arms.

#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"

#include "TestDeviceHelper.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

constexpr uint32_t kRowLimit = 1048575u;
constexpr uint32_t kRows = 1000000u;
constexpr uint32_t kMiddleChurnRounds = 1000u;
constexpr uint32_t kBatchChurnRounds = 10000u;
constexpr uint32_t kBatchSize = 3u;
constexpr uint32_t kSeed = 7782u;

using Clock = std::chrono::steady_clock;

double NanosecondsPerCall(Clock::time_point from, Clock::time_point to, uint64_t calls)
{
    return std::chrono::duration<double, std::nano>(to - from).count() / static_cast<double>(calls);
}

GPUInstance MakeRow()
{
    GPUInstance row{};
    row.meshIndex = 1u;
    row.boundingRadius = 1.0f;
    return row;
}

class GPUSceneAddPathMicrobenchmark : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateVulkanDeviceFast();
        if (!m_Device)
            GTEST_SKIP() << "No Vulkan device available";
    }

    void TearDown() override
    {
        if (m_Device)
            m_Device->Shutdown();
    }

    std::unique_ptr<GPUScene> MakeScene()
    {
        auto scene = std::make_unique<GPUScene>(m_Device.get());
        EXPECT_TRUE(scene->Initialize(kRowLimit, 1u));
        EXPECT_EQ(scene->GetInstanceRowLimit(), kRowLimit) << "the device lowers the row limit";
        return scene;
    }

    static void Fill(GPUScene& scene, uint32_t rows)
    {
        for (uint32_t row = 0; row < rows; ++row)
            scene.AddInstance(MakeRow());
    }

    std::unique_ptr<IDevice> m_Device;
};

} // namespace

// Manual measurement only; run it by name with --gtest_also_run_disabled_tests.
// (a) adds into an empty scene; (b) removes of every row in add order, then adds;
// (c) a removed slot in the middle, then two adds, with one free slot kept near the top;
// (d) three removes of random live rows, then three adds.
TEST_F(GPUSceneAddPathMicrobenchmark, DISABLED_AddAndRemoveNanosecondsPerCall)
{
    const char* output = std::getenv("GE_RENDER_BENCH_JSON");
    if (!output || !*output)
        GTEST_SKIP() << "Set GE_RENDER_BENCH_JSON to an output path to opt in";
    nlohmann::json report;
    std::mt19937 random(kSeed);

    {
        auto scene = MakeScene();
        const Clock::time_point begin = Clock::now();
        Fill(*scene, kRows);
        report["a_addIntoEmptyNs"] = NanosecondsPerCall(begin, Clock::now(), kRows);
        ASSERT_EQ(scene->GetInstanceCount(), kRows);
    }

    {
        auto scene = MakeScene();
        Fill(*scene, kRows);
        const Clock::time_point removeBegin = Clock::now();
        for (uint32_t row = 0; row < kRows; ++row)
            scene->RemoveInstance(row);
        const Clock::time_point addBegin = Clock::now();
        report["b_removeInAddOrderNs"] = NanosecondsPerCall(removeBegin, addBegin, kRows);
        Fill(*scene, kRows);
        report["b_addAfterClearNs"] = NanosecondsPerCall(addBegin, Clock::now(), kRows);
        ASSERT_EQ(scene->GetInstanceCount(), kRows);
    }

    {
        auto scene = MakeScene();
        Fill(*scene, kRows);
        const uint32_t topFree = kRows - 2u;
        scene->RemoveInstance(topFree);
        std::uniform_int_distribution<uint32_t> pick(0u, topFree - 1u);
        Clock::duration addTime{};
        for (uint32_t round = 0; round < kMiddleChurnRounds; ++round)
        {
            scene->RemoveInstance(pick(random));
            const Clock::time_point begin = Clock::now();
            scene->AddInstance(MakeRow());
            const uint32_t second = scene->AddInstance(MakeRow());
            addTime += Clock::now() - begin;
            scene->RemoveInstance(second);
        }
        report["c_addAfterMiddleRemoveNs"] =
            std::chrono::duration<double, std::nano>(addTime).count() / (2.0 * kMiddleChurnRounds);
        ASSERT_EQ(scene->GetLiveInstanceCount(), kRows - 1u);
    }

    {
        auto scene = MakeScene();
        Fill(*scene, kRows);
        // The top row stays live, so the scan bound stays at kRows.
        std::uniform_int_distribution<uint32_t> pick(0u, kRows - 2u);
        Clock::duration removeTime{};
        Clock::duration addTime{};
        uint64_t addCalls = 0;
        for (uint32_t round = 0; round < kBatchChurnRounds; ++round)
        {
            const Clock::time_point removeBegin = Clock::now();
            for (uint32_t release = 0; release < kBatchSize; ++release)
                scene->RemoveInstance(pick(random));
            const Clock::time_point addBegin = Clock::now();
            while (scene->GetLiveInstanceCount() < kRows)
            {
                scene->AddInstance(MakeRow());
                ++addCalls;
            }
            removeTime += addBegin - removeBegin;
            addTime += Clock::now() - addBegin;
        }
        const double removeCalls = static_cast<double>(kBatchChurnRounds) * kBatchSize;
        report["d_batchRemoveNs"] = std::chrono::duration<double, std::nano>(removeTime).count() / removeCalls;
        report["d_batchAddNs"] =
            std::chrono::duration<double, std::nano>(addTime).count() / static_cast<double>(addCalls);
        ASSERT_EQ(scene->GetLiveInstanceCount(), kRows);
    }

    std::ofstream file(output);
    ASSERT_TRUE(file.is_open()) << output;
    file << report.dump(2) << '\n';
    ASSERT_TRUE(file.good()) << output;
}
