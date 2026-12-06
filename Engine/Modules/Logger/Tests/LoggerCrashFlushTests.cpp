#include <gtest/gtest.h>

#include "Logger/Logger.h"
#include "Logger/RingBufferSink.h"
#include "LoggerInternals.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{

using namespace Logger;
using namespace std::chrono_literals;

// A sink that parks inside Write() until it is released. Dispatched from
// Log::Critical, it reproduces the shape a crash handler has to survive: the
// CALLING thread holds Log's sink write lock for as long as the sink stays inside
// Write, so the drain thread cannot reach the sinks and cannot acknowledge a
// flush. A thread that faulted inside a sink leaves the process in exactly this
// state, minus the ability to ever release.
class BlockingSink : public LogSink
{
  public:
    void Write(const LogMessage& message) override
    {
        const int writers = m_WritersInside.fetch_add(1) + 1;
        if (writers > 1)
            m_SawConcurrentWrite.store(true);
        if (m_OnWrite)
            m_OnWrite();
        m_InsideWrite.store(true, std::memory_order_release);
        {
            std::unique_lock<std::mutex> lock(m_Mutex);
            m_Gate.wait(lock, [this] { return m_Released; });
            m_Written.push_back(message.Message);
        }
        m_WritersInside.fetch_sub(1);
    }

    void Flush() override {}
    bool ShouldLog(LogLevel) const override { return true; }
    std::string GetName() const override { return "BlockingSink"; }

    bool IsInsideWrite() const { return m_InsideWrite.load(std::memory_order_acquire); }
    bool SawConcurrentWrite() const { return m_SawConcurrentWrite.load(); }

    // The messages in the order their writes ended.
    std::vector<std::string> GetWritten()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        return m_Written;
    }

    void Release()
    {
        {
            std::lock_guard<std::mutex> lock(m_Mutex);
            m_Released = true;
        }
        m_Gate.notify_all();
    }

    // Runs at the top of Write, i.e. on the thread that already holds Log's sink
    // mutex. Used to exercise a crash flush issued from that thread. Must be set
    // before the sink is handed to Log.
    void SetOnWrite(std::function<void()> callback) { m_OnWrite = std::move(callback); }

  private:
    std::mutex m_Mutex;
    std::condition_variable m_Gate;
    bool m_Released = false;
    std::vector<std::string> m_Written;
    std::atomic<bool> m_InsideWrite{false};
    std::atomic<int> m_WritersInside{0};
    std::atomic<bool> m_SawConcurrentWrite{false};
    std::function<void()> m_OnWrite;
};

// Sets its flag when it is destroyed, so a test can tell whether a sink outlives the call that removed it.
class DestroyReportingSink : public BlockingSink
{
  public:
    explicit DestroyReportingSink(std::shared_ptr<std::atomic<bool>> destroyed) : m_Destroyed(std::move(destroyed)) {}
    ~DestroyReportingSink() override { m_Destroyed->store(true); }

  private:
    std::shared_ptr<std::atomic<bool>> m_Destroyed;
};

// Releases its sink on destruction, so no assertion failure or exception can
// leave a worker parked in Write (which would hang the whole suite).
class SinkReleaser
{
  public:
    explicit SinkReleaser(BlockingSink& sink) : m_Sink(sink) {}
    ~SinkReleaser() { m_Sink.Release(); }

  private:
    BlockingSink& m_Sink;
};

class CrashFlushTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        Log::Config cfg;
        cfg.GlobalMinLevel = LogLevel::Trace;
        cfg.EnableSourceLocation = false;
        Log::Initialize(cfg);
        Log::ClearSinks();
    }

    void TearDown() override { Log::Shutdown(); }

    // Adds a BlockingSink and parks a worker inside it via Log::Critical, which
    // dispatches synchronously while holding the sink write lock. Returns once the
    // sink reports it is inside Write.
    BlockingSink* WedgeSinkMutex(std::thread& worker)
    {
        auto owned = std::make_unique<BlockingSink>();
        BlockingSink* sink = owned.get();
        Log::AddSink(std::move(owned));

        worker = std::thread([] { Log::Critical("wedge the sink mutex"); });
        WaitUntilInsideWrite(*sink);
        return sink;
    }

    // Returns when the sink reports it is inside Write, or after 5 s.
    static void WaitUntilInsideWrite(const BlockingSink& sink)
    {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!sink.IsInsideWrite() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
    }
};

// RED ARM. Log::Flush() is an unbounded barrier: while the sink write lock is held it
// does not return at all. Waiting is its contract, which is precisely why a
// death path must not call it. Performed on a worker so the wait is observed
// rather than suffered.
TEST_F(CrashFlushTest, UnboundedFlushDoesNotReturnWhileSinkMutexIsHeld)
{
    std::thread wedge;
    BlockingSink* sink = WedgeSinkMutex(wedge);
    ASSERT_TRUE(sink->IsInsideWrite());

    std::future<void> flushed = std::async(std::launch::async, [] { Log::Flush(); });
    const std::future_status parked = flushed.wait_for(1s);

    sink->Release();
    flushed.wait();
    wedge.join();

    EXPECT_EQ(parked, std::future_status::timeout);
}

// GREEN ARM, same condition: the bounded flush returns, and reports that the
// flush did not complete.
TEST_F(CrashFlushTest, FlushForCrashReturnsWhileSinkMutexIsHeld)
{
    std::thread wedge;
    BlockingSink* sink = WedgeSinkMutex(wedge);
    ASSERT_TRUE(sink->IsInsideWrite());
    SinkReleaser releaser(*sink);

    constexpr auto kTimeout = 200ms;
    const auto start = std::chrono::steady_clock::now();
    const bool acknowledged = Log::FlushForCrash(kTimeout);
    const auto elapsed = std::chrono::steady_clock::now() - start;

    EXPECT_FALSE(acknowledged);
    EXPECT_GE(elapsed, kTimeout);
    EXPECT_LT(elapsed, 5s);

    sink->Release();
    wedge.join();
}

// The crashing thread is often the one holding the sink write lock. Log's mutexes are
// non-recursive, so any path that blocks on them from that thread self-deadlocks.
TEST_F(CrashFlushTest, FlushForCrashReturnsOnTheThreadHoldingTheSinkMutex)
{
    auto owned = std::make_unique<BlockingSink>();
    BlockingSink* sink = owned.get();

    std::atomic<bool> callbackRan{false};
    std::atomic<bool> acknowledged{true};
    sink->SetOnWrite([&]
    {
        acknowledged.store(Log::FlushForCrash(100ms));
        callbackRan.store(true);
    });
    Log::AddSink(std::move(owned));

    // Critical dispatches inline under the sink write lock, so the callback runs on a
    // thread that already owns it.
    std::thread wedge([] { Log::Critical("crash flush from inside a sink"); });

    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!sink->IsInsideWrite() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(1ms);
    sink->Release();
    wedge.join();

    EXPECT_TRUE(callbackRan.load());
    EXPECT_FALSE(acknowledged.load());
}

// Nothing blocked: the bounded flush must still be a real barrier.
TEST_F(CrashFlushTest, FlushForCrashDeliversWhenNothingIsBlocked)
{
    auto owned = std::make_unique<RingBufferSink>(1000);
    RingBufferSink* spy = owned.get();
    Log::AddSink(std::move(owned));

    constexpr int kCount = 200;
    for (int i = 0; i < kCount; ++i)
        Log::Info("crash-flush delivery {}", i);

    EXPECT_TRUE(Log::FlushForCrash(5s));
    EXPECT_EQ(spy->GetCount(), static_cast<size_t>(kCount));
}

// Called FROM the drain thread — i.e. a fault inside a sink — nothing is or can be
// flushed, so it must report failure. Reporting success there suppresses the caller's
// tail-missing warning in precisely the case where the tail IS lost.
TEST_F(CrashFlushTest, FlushForCrashReportsFailureWhenIssuedFromTheDrainThread)
{
    std::atomic<bool> ran{false};
    std::atomic<bool> acknowledged{true};

    auto owned = std::make_unique<BlockingSink>();
    BlockingSink* sink = owned.get();
    // Runs inside Write on whichever thread dispatched it. Log::Info is delivered by
    // the drain thread, so this observes the drain-thread branch specifically.
    sink->SetOnWrite([&] {
        acknowledged.store(Log::FlushForCrash(100ms));
        ran.store(true);
    });
    SinkReleaser releaser(*sink);
    Log::AddSink(std::move(owned));

    Log::Info("crash flush from the drain thread");

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!ran.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);

    ASSERT_TRUE(ran.load()) << "the sink never ran; the branch under test was not reached";
    EXPECT_FALSE(acknowledged.load());
}

// With no drain thread the flush is synchronous, and must still report success.
TEST_F(CrashFlushTest, FlushForCrashSucceedsAfterShutdown)
{
    auto owned = std::make_unique<RingBufferSink>(1000);
    Log::AddSink(std::move(owned));
    Log::Info("before shutdown");

    Log::Shutdown();
    EXPECT_TRUE(Log::FlushForCrash(1s));

    Log::Config cfg;
    cfg.GlobalMinLevel = LogLevel::Trace;
    Log::Initialize(cfg);
}

constexpr std::string_view kParkMessage = "park the drain thread";

// The wait that tells "returned while a write is parked" from "waits for the write".
constexpr auto kReturnWait = 1s;

class SinkWriteParkedTest : public CrashFlushTest
{
  protected:
    // Adds a BlockingSink and logs one record, so the drain thread parks inside the sink's Write.
    BlockingSink* ParkDrainThreadInSink()
    {
        auto owned = std::make_unique<BlockingSink>();
        BlockingSink* sink = owned.get();
        Log::AddSink(std::move(owned));
        Log::Info(kParkMessage);
        WaitUntilInsideWrite(*sink);
        return sink;
    }
};

// The calls that read or change the sink list do not wait for a sink's Write. A record logged after AddSink
// returns reaches the added sink; the batch in flight keeps the list it started with.
TEST_F(SinkWriteParkedTest, SinkListCallsReturnWhileTheDrainThreadWrites)
{
    BlockingSink* parked = ParkDrainThreadInSink();
    ASSERT_TRUE(parked->IsInsideWrite());
    SinkReleaser releaser(*parked);

    auto added = std::make_unique<RingBufferSink>(16);
    RingBufferSink* spy = added.get();
    std::future<size_t> listCalls = std::async(std::launch::async, [&added]
    {
        Log::AddSink(std::move(added));
        Log::SetLogLevel(LogLevel::Trace);
        return Log::GetSinkCount();
    });
    const std::future_status returned = listCalls.wait_for(kReturnWait);
    Log::Info("logged while the drain thread writes");

    parked->Release();
    const size_t sinkCount = listCalls.get();
    Log::Flush();

    EXPECT_EQ(returned, std::future_status::ready);
    EXPECT_EQ(sinkCount, 2u);
    const auto messages = spy->GetMessages({}).Messages;
    ASSERT_EQ(messages.size(), 1u);
    EXPECT_EQ(messages[0].Message, "logged while the drain thread writes");
}

// Writers take turns: a Critical record waits for the parked write, never enters the same sink at the same
// time, and is written after the parked record.
TEST_F(SinkWriteParkedTest, CriticalWaitsForTheWriteInFlight)
{
    BlockingSink* parked = ParkDrainThreadInSink();
    ASSERT_TRUE(parked->IsInsideWrite());
    SinkReleaser releaser(*parked);

    std::future<void> critical =
        std::async(std::launch::async, [] { Log::Critical("critical while the drain thread writes"); });
    const std::future_status returned = critical.wait_for(kReturnWait);

    parked->Release();
    critical.get();
    Log::Flush();

    EXPECT_EQ(returned, std::future_status::timeout);
    EXPECT_FALSE(parked->SawConcurrentWrite());
    const std::vector<std::string> expected{std::string(kParkMessage), "critical while the drain thread writes"};
    EXPECT_EQ(parked->GetWritten(), expected);
}

// A Critical record reaches the sinks after the record its thread queued before it. The test holds QueueMutex
// while the Critical call runs, so the drain thread cannot write the queued record first.
TEST_F(SinkWriteParkedTest, CriticalIsWrittenAfterTheRecordItsThreadQueued)
{
    Log::LoggerState& state = *Log::GetStateForSharing();
    BlockingSink* parked = ParkDrainThreadInSink();
    ASSERT_TRUE(parked->IsInsideWrite());
    SinkReleaser releaser(*parked);

    std::promise<void> infoLogged;
    std::promise<void> logCritical;
    std::future<void> criticalGo = logCritical.get_future();
    std::future<void> worker = std::async(std::launch::async, [&infoLogged, &criticalGo]
    {
        Log::Info("queued before the critical");
        infoLogged.set_value();
        criticalGo.wait();
        Log::Critical("critical after the queued record");
    });
    infoLogged.get_future().wait();

    {
        std::unique_lock<std::mutex> queueLock(state.QueueMutex);
        parked->Release();
        // Returns when the drain thread ends its write. It then waits for QueueMutex.
        { std::lock_guard<std::mutex> writeLock(state.SinkWriteMutex); }
        logCritical.set_value();
        // QueueMutex is released when the Critical call returns or holds the sink write lock.
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (worker.wait_for(0s) != std::future_status::ready && std::chrono::steady_clock::now() < deadline)
        {
            if (!state.SinkWriteMutex.try_lock())
                break;
            state.SinkWriteMutex.unlock();
            std::this_thread::yield();
        }
    }
    worker.get();
    Log::Flush();

    const std::vector<std::string> expected{std::string(kParkMessage), "queued before the critical",
                                            "critical after the queued record"};
    EXPECT_EQ(parked->GetWritten(), expected);
}

// Shutdown returns only after the write in flight ends, and the removed sink is destroyed when it returns.
TEST_F(SinkWriteParkedTest, ShutdownWaitsForTheWriteInFlight)
{
    auto destroyed = std::make_shared<std::atomic<bool>>(false);
    auto owned = std::make_unique<DestroyReportingSink>(destroyed);
    BlockingSink* sink = owned.get();
    Log::AddSink(std::move(owned));
    std::thread writer([] { Log::Critical("park a Critical writer"); });
    WaitUntilInsideWrite(*sink);
    if (!sink->IsInsideWrite())
    {
        sink->Release();
        writer.join();
        FAIL() << "the Critical writer did not reach the sink's Write before the wait ended";
    }

    std::future<bool> shutdown = std::async(std::launch::async, [destroyed]
    {
        Log::Shutdown();
        return destroyed->load();
    });
    const std::future_status returned = shutdown.wait_for(kReturnWait);

    sink->Release();
    const bool destroyedWhenShutdownReturned = shutdown.get();
    writer.join();

    Log::Config cfg;
    cfg.GlobalMinLevel = LogLevel::Trace;
    Log::Initialize(cfg);

    EXPECT_EQ(returned, std::future_status::timeout);
    EXPECT_TRUE(destroyedWhenShutdownReturned);
}

// ClearSinks returns only after the write in flight ends, and the removed sink is destroyed when it returns.
// The test completes the flush request of ClearSinks while the drain thread is parked in Write, so ClearSinks
// reaches SinkWriteLock.
TEST_F(SinkWriteParkedTest, ClearSinksWaitsForTheWriteInFlight)
{
    Log::LoggerState& state = *Log::GetStateForSharing();
    auto destroyed = std::make_shared<std::atomic<bool>>(false);
    auto owned = std::make_unique<DestroyReportingSink>(destroyed);
    BlockingSink* sink = owned.get();
    Log::AddSink(std::move(owned));
    Log::Info(kParkMessage);
    WaitUntilInsideWrite(*sink);
    if (!sink->IsInsideWrite())
    {
        sink->Release();
        FAIL() << "the drain thread did not reach the sink's Write before the wait ended";
    }

    auto clearSinksReturned = std::make_shared<std::promise<bool>>();
    std::future<bool> clearSinks = clearSinksReturned->get_future();
    std::thread clearSinksCaller([destroyed, clearSinksReturned]
    {
        Log::ClearSinks();
        clearSinksReturned->set_value(destroyed->load());
    });

    constexpr auto kFlushQueueWait = 5s;
    std::promise<void> flushPromise;
    bool flushQueued = false;
    {
        std::unique_lock<std::mutex> queueLock(state.QueueMutex);
        flushQueued =
            state.QueueCV.wait_for(queueLock, kFlushQueueWait, [&state] { return !state.FlushPromises.empty(); });
        if (flushQueued)
        {
            flushPromise = std::move(state.FlushPromises.back());
            state.FlushPromises.pop_back();
        }
    }
    if (flushQueued)
        flushPromise.set_value();

    const std::future_status returned = clearSinks.wait_for(kReturnWait);

    sink->Release();
    constexpr auto kClearSinksWait = 5s;
    if (clearSinks.wait_for(kClearSinksWait) != std::future_status::ready)
    {
        // The stuck thread may hold a logger lock, so TearDown would hang too.
        ADD_FAILURE() << "ClearSinks did not return within 5 s after the parked write ended";
        std::_Exit(EXIT_FAILURE);
    }
    const bool destroyedWhenClearSinksReturned = clearSinks.get();
    clearSinksCaller.join();

    EXPECT_TRUE(flushQueued);
    EXPECT_EQ(returned, std::future_status::timeout);
    EXPECT_TRUE(destroyedWhenClearSinksReturned);
}

} // namespace
