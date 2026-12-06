// Measures the GPU scene's row writes (GPUScene::UpdateInstances) and two world box reads a frame, as shadows do.
// Not a gate: run it by name with --gtest_also_run_disabled_tests and GE_RENDER_BENCH_JSON set to the report's path.
// It uses only GPU scene API that older trees also have, so one file times both sides of a change.

#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Types/FunctionRef.h"

#include "TestDeviceHelper.h"

#include <algorithm>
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
constexpr uint32_t kRows = 200000u;
constexpr uint32_t kMovingRows = 2000u;
constexpr uint32_t kWarmFrames = 30u;
constexpr uint32_t kFrames = 300u;
constexpr uint32_t kSeed = 7919u;
// Six rows sit on the faces of the box [-kFace - 1, kFace + 1]^3; every other row stays inside [-kInside, kInside]^3.
constexpr float kFace = 1000.0f;
constexpr float kInside = 500.0f;
constexpr uint32_t kFaceRows = 6u;
// The row on the +x face; the face pose moves it between x = kFace and x = kFace - 1 each frame.
constexpr uint32_t kMovingFaceRow = 1u;

using Clock = std::chrono::steady_clock;

GPUInstance MakeBoundsRow(const Vector3& center)
{
    GPUInstance row{};
    row.meshIndex = 1u;
    row.boundingCenter = center;
    row.boundingRadius = 1.0f;
    return row;
}

// Runs the row phase on the calling thread, so no reading holds a thread start.
void RunRangesOnThisThread(size_t count, FunctionRef<void(size_t, size_t)> body)
{
    body(0, count);
}

nlohmann::json MicrosecondSpread(std::vector<double> times)
{
    std::sort(times.begin(), times.end());
    return {{"medianUs", times[times.size() / 2]}, {"p95Us", times[(times.size() * 95) / 100]}};
}

class GPUSceneRowWriteMicrobenchmark : public ::testing::Test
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

    // kRows rows: the six face rows first, then the inside rows at seeded places.
    std::unique_ptr<GPUScene> MakeScene(std::mt19937& random)
    {
        auto scene = std::make_unique<GPUScene>(m_Device.get());
        EXPECT_TRUE(scene->Initialize(kRowLimit, 1u));
        const Vector3 faceCenters[kFaceRows] = {{-kFace, 0, 0}, {kFace, 0, 0},  {0, -kFace, 0},
                                                {0, kFace, 0},  {0, 0, -kFace}, {0, 0, kFace}};
        for (const Vector3& center : faceCenters)
            scene->AddInstance(MakeBoundsRow(center));
        std::uniform_real_distribution<float> inside(-kInside, kInside);
        for (uint32_t row = kFaceRows; row < kRows; ++row)
            scene->AddInstance(MakeBoundsRow({inside(random), inside(random), inside(random)}));
        return scene;
    }

    // One pose: each frame writes kMovingRows inside rows to new inside places, plus the +x face row when
    // `moveFaceRow` is set, then reads the world box twice. Only the writes and the reads are timed; the upload of
    // the written rows runs after them, untimed, so the upload ring stays in its steady state.
    nlohmann::json RunPose(bool moveFaceRow)
    {
        std::mt19937 random(kSeed);
        auto scene = MakeScene(random);
        std::uniform_real_distribution<float> inside(-kInside, kInside);
        const uint32_t rowStep = (kRows - kFaceRows) / kMovingRows;
        std::vector<GPUScene::InstanceWrite> writes;
        std::vector<double> writeUs;
        std::vector<double> boundsUs;
        std::vector<double> frameUs;
        for (uint32_t frame = 0; frame < kWarmFrames + kFrames; ++frame)
        {
            writes.clear();
            for (uint32_t moving = 0; moving < kMovingRows; ++moving)
                writes.push_back({kFaceRows + moving * rowStep,
                                  MakeBoundsRow({inside(random), inside(random), inside(random)})});
            const float faceRowX = frame % 2u == 0u ? kFace - 1.0f : kFace;
            if (moveFaceRow)
                writes.push_back({kMovingFaceRow, MakeBoundsRow({faceRowX, 0, 0})});

            const Clock::time_point writeBegin = Clock::now();
            scene->UpdateInstances(writes, RunRangesOnThisThread);
            const Clock::time_point readBegin = Clock::now();
            Vector3 cullMin, cullMax, fitMin, fitMax;
            const bool cullRead = scene->GetInstancesWorldBounds(cullMin, cullMax);
            const bool fitRead = scene->GetInstancesWorldBounds(fitMin, fitMax);
            const Clock::time_point readEnd = Clock::now();

            EXPECT_TRUE(cullRead && fitRead);
            EXPECT_EQ(fitMax.x, moveFaceRow ? faceRowX + 1.0f : kFace + 1.0f) << "frame " << frame;
            EXPECT_EQ(fitMin.x, -kFace - 1.0f) << "frame " << frame;
            scene->AdvanceFrameSlot();
            scene->FlushGPUBuffers();
            if (frame < kWarmFrames)
                continue;
            writeUs.push_back(std::chrono::duration<double, std::micro>(readBegin - writeBegin).count());
            boundsUs.push_back(std::chrono::duration<double, std::micro>(readEnd - readBegin).count());
            frameUs.push_back(writeUs.back() + boundsUs.back());
        }
        return {{"writesPerFrame", writes.size()},
                {"write", MicrosecondSpread(writeUs)},
                {"bounds", MicrosecondSpread(boundsUs)},
                {"frame", MicrosecondSpread(frameUs)}};
    }

    std::unique_ptr<IDevice> m_Device;
};

} // namespace

// Manual measurement only; run it by name with --gtest_also_run_disabled_tests.
// "inside": only inside rows move, so the box stays the same each frame.
// "face": the same writes and one row on a face of the box, which moves each frame.
TEST_F(GPUSceneRowWriteMicrobenchmark, DISABLED_RowWritesAndWorldBoundsMicrosecondsPerFrame)
{
    const char* output = std::getenv("GE_RENDER_BENCH_JSON");
    if (!output || !*output)
        GTEST_SKIP() << "Set GE_RENDER_BENCH_JSON to an output path to opt in";
    nlohmann::json report;
    report["rows"] = kRows;
    report["frames"] = kFrames;
    report["inside"] = RunPose(/*moveFaceRow=*/false);
    report["face"] = RunPose(/*moveFaceRow=*/true);

    std::ofstream file(output);
    ASSERT_TRUE(file.is_open()) << output;
    file << report.dump(2) << '\n';
    ASSERT_TRUE(file.good()) << output;
}
