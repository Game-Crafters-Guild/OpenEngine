// The large passes of a render graph frame record on the engine's job workers with no switch to set, as RuntimeHost
// and the Editor connect it (ConnectRecordWorkers). Counted on a device with no driver, so the frames need no GPU.

#include "Engine/Rendering/RenderGraphRecordWorkers.h"

#include "Core/Engine.h"
#include "FramePools.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "RGRecordStubDevice.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "TemporaryWorkspaceEngineFixture.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Rendering::RenderGraph;

namespace
{
constexpr uint32_t kPasses = 4;
// The longest that a test waits for another thread before it reports a failure in place of a hang.
constexpr std::chrono::seconds kHangGuard{10};

// Declares kPasses passes in one submission, each of the fewest draws that record on a worker. Pass i runs body(i).
void DeclareLargePasses(RGFrame& frame, const std::function<void(uint32_t)>& body)
{
    static constexpr std::array<const char*, kPasses> kNames = {"Large0", "Large1", "Large2", "Large3"};
    TextureDesc desc{};
    desc.width = 16;
    desc.height = 16;
    desc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    desc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget);
    frame.BeginFrame(0);
    for (uint32_t pass = 0; pass < kPasses; ++pass)
    {
        const RGTexture color = frame.CreateTexture(kNames[pass], desc);
        frame.AddPass(kNames[pass], 0,
                      [color](RGPassBuilder& p)
                      {
                          p.AllowRecordOnWorker(RGFrame::kMinWorkerPassDraws);
                          p.AttachColor(0, color, {.Load = RGLoadOp::Clear});
                      },
                      [&body, pass](RGContext&) { body(pass); });
        frame.MarkOutput(color);
    }
}

// A frame on a device with no driver, connected as the hosts connect theirs.
struct ConnectedFrame
{
    RenderGraph::Test::RecordStubDevice Device;
    RenderGraph::Test::FramePools Pools{&Device};
    RGFrame Frame{&Device, &Pools.Persistent, &Pools.Transient, &Pools.Ring};

    ConnectedFrame() { ConnectRecordWorkers(Frame); }
};

// A gate that threads wait at until Open, or until kHangGuard passes.
class Gate
{
  public:
    void Open()
    {
        std::lock_guard lock(m_Mutex);
        m_Open = true;
        m_Changed.notify_all();
    }
    // Counts the caller as arrived and waits. False when the wait ended without Open.
    bool Wait()
    {
        std::unique_lock lock(m_Mutex);
        ++m_Arrived;
        m_Changed.notify_all();
        return m_Changed.wait_for(lock, kHangGuard, [this] { return m_Open; });
    }
    bool WaitForArrivals(size_t count)
    {
        std::unique_lock lock(m_Mutex);
        return m_Changed.wait_for(lock, kHangGuard, [this, count] { return m_Arrived >= count; });
    }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Changed;
    size_t m_Arrived = 0;
    bool m_Open = false;
};

class RenderGraphRecordWorkersOnEngine : public Testing::TemporaryWorkspaceEngineFixture
{
};
} // namespace

TEST(RenderGraphRecordWorkers, LargePassesRecordOnWorkersByDefault)
{
    ConnectedFrame connected;
    std::atomic<uint32_t> recorded{0};
    const std::function<void(uint32_t)> body = [&recorded](uint32_t) { ++recorded; };
    DeclareLargePasses(connected.Frame, body);
    connected.Frame.Execute();
    EXPECT_EQ(recorded.load(), kPasses);
    EXPECT_EQ(connected.Frame.Stats().WorkerPasses, kPasses);
}

// Two passes record at the same time: each of the first two bodies waits until the other one runs.
TEST_F(RenderGraphRecordWorkersOnEngine, PassesRecordAtTheSameTime)
{
    ConnectedFrame connected;
    Gate both;
    std::atomic<uint32_t> running{0};
    std::atomic<bool> met{true};
    const std::function<void(uint32_t)> body = [&](uint32_t)
    {
        const uint32_t arrival = ++running;
        if (arrival == 2u)
            both.Open();
        if (arrival <= 2u && !both.Wait())
            met = false;
    };
    DeclareLargePasses(connected.Frame, body);
    connected.Frame.Execute();
    EXPECT_TRUE(met.load()) << "no second pass started while the first one recorded";
}

// While other jobs hold every worker, the frame's thread records each pass itself and waits for none of them.
TEST_F(RenderGraphRecordWorkersOnEngine, TheFramesThreadRecordsEveryPassWhileOtherJobsHoldTheWorkers)
{
    JobSystem::WorkStealingThreadPool& pool = EngineCore::GetInstance().GetJobSystem();
    const auto hold = std::make_shared<Gate>();
    for (size_t worker = 0; worker < pool.GetWorkerCount(); ++worker)
        pool.EnqueueWork([hold] { (void)hold->Wait(); });
    ASSERT_TRUE(hold->WaitForArrivals(pool.GetWorkerCount()));

    ConnectedFrame connected;
    std::array<std::thread::id, kPasses> recordedOn{};
    const std::function<void(uint32_t)> body = [&recordedOn](uint32_t pass)
    { recordedOn[pass] = std::this_thread::get_id(); };
    DeclareLargePasses(connected.Frame, body);
    const auto start = std::chrono::steady_clock::now();
    connected.Frame.Execute();
    const auto took = std::chrono::steady_clock::now() - start;
    hold->Open();

    EXPECT_LT(took, kHangGuard) << "Execute waited until the workers were free";
    for (uint32_t pass = 0; pass < kPasses; ++pass)
        EXPECT_EQ(recordedOn[pass], std::this_thread::get_id()) << "pass " << pass;
}

// A pass that throws on a worker ends Execute on the frame's thread, as a pass that records inline does. A list that
// did not end is then not submitted.
TEST_F(RenderGraphRecordWorkersOnEngine, AThrowInAPassReachesTheCallerOfExecute)
{
    ConnectedFrame connected;
    const std::thread::id frameThread = std::this_thread::get_id();
    Gate thrown;
    std::atomic<bool> threwOnAWorker{false};
    const std::function<void(uint32_t)> body = [&](uint32_t)
    {
        // The frame's thread waits in its first pass, so a worker takes another one and throws.
        if (std::this_thread::get_id() == frameThread)
        {
            (void)thrown.Wait();
            return;
        }
        threwOnAWorker = true;
        thrown.Open();
        throw std::runtime_error("a pass failed to record");
    };
    DeclareLargePasses(connected.Frame, body);
    EXPECT_THROW(connected.Frame.Execute(), std::runtime_error);
    EXPECT_TRUE(threwOnAWorker.load());
}
