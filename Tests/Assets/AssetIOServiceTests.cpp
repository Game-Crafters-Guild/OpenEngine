#include <gtest/gtest.h>
#include "Assets/AssetDecodeGate.h"
#include "Assets/AssetDecodeInputFiles.h"
#include "Assets/AssetIOService.h"
#include "Assets/TextureCookWorkers.h"
#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/NoFileIoScope.h"
#include "JobSystem/TaskHandle.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "ProcessThreadCount.h"
#include "TestTempDir.h"
#include "../Jobs/HeldWorkers.h"
#include <algorithm>
#include <any>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr auto kResultTimeout = std::chrono::seconds(10);
// Longer than kResultTimeout: a wait for work that a Hold blocks runs out before the Hold lets the work go.
constexpr auto kHoldTimeout = 3 * kResultTimeout;

AssetMetadata MakeMetadata(const std::filesystem::path& path, size_t fileSize,
                           AssetType type = AssetType::Unknown)
{
    AssetMetadata metadata;
    metadata.Guid = GameEngine::GUID::Generate();
    metadata.Path = path;
    metadata.Name = path.stem().string();
    metadata.Extension = path.extension().string();
    metadata.Type = type;
    metadata.FileSize = fileSize;
    return metadata;
}

void WriteFile(const std::filesystem::path& path, const std::string& content)
{
    std::ofstream file(path, std::ios::binary);
    file << content;
}

} // namespace

class AssetIOServiceTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        testDir = TestUtils::MakeUniqueTempDirectory("asset_io_service_test");
        std::filesystem::create_directories(testDir);

        jobSystem = std::make_unique<JobSystem::WorkStealingThreadPool>(2);
        readQueue = std::make_unique<FileSystem::FileReadQueue>(*jobSystem);
        service = std::make_unique<AssetIOService>();
        // Two workers give a decode gate of one slot: one request is admitted at a time, so the
        // claim/queue split of the priority, cancel and shutdown tests is deterministic.
        service->Start(*readQueue);
    }

    void TearDown() override
    {
        if (service)
            service->Stop();
        service.reset();
        readQueue.reset();
        if (jobSystem)
            jobSystem->Shutdown();
        jobSystem.reset();
        std::filesystem::remove_all(testDir);
    }

    // A read request whose decode continuation stashes the bytes and whose
    // failure path stores the first error and counts every call. Exactly one
    // of the two futures resolves.
    struct CapturedRead
    {
        std::shared_ptr<std::promise<Vector<uint8>>> BytesPromise = std::make_shared<std::promise<Vector<uint8>>>();
        std::shared_ptr<std::promise<String>> FailurePromise = std::make_shared<std::promise<String>>();
        std::shared_ptr<std::atomic<int>> FailureCount = std::make_shared<std::atomic<int>>(0);
        std::shared_ptr<std::atomic<int>> SubmittedCount = std::make_shared<std::atomic<int>>(0);
        std::future<Vector<uint8>> Bytes = BytesPromise->get_future();
        std::future<String> Failure = FailurePromise->get_future();
    };

    AssetIOService::ReadRequest MakeCapturedRequest(const AssetMetadata& metadata, CapturedRead& capture,
                                                    AssetLoadPriority priority = AssetLoadPriority::Normal)
    {
        AssetIOService::ReadRequest request;
        request.AssetGuid = metadata.Guid;
        request.Metadata = metadata;
        request.Priority = priority;
        request.ProcessData = [bytesPromise = capture.BytesPromise](ByteBuffer data) -> SharedPtr<Asset>
        {
            bytesPromise->set_value(Vector<uint8>(data.begin(), data.end()));
            return SharedPtr<Asset>{};
        };
        request.OnFailure = [failurePromise = capture.FailurePromise, failureCount = capture.FailureCount](const String& error)
        {
            if (failureCount->fetch_add(1) == 0)
                failurePromise->set_value(error);
        };
        request.OnSubmitted = [submittedCount = capture.SubmittedCount](const JobSystem::TaskHandle&)
        { submittedCount->fetch_add(1); };
        return request;
    }

    // A point that blocks each caller of Blocker() until Release, at most kHoldTimeout so that a failing
    // run ends. Entered is ready once a caller reached it. The destructor releases it.
    struct Hold
    {
        std::shared_ptr<std::promise<void>> EnteredPromise = std::make_shared<std::promise<void>>();
        std::shared_ptr<std::atomic<bool>> EnteredOnce = std::make_shared<std::atomic<bool>>(false);
        std::shared_ptr<std::promise<void>> ReleasePromise = std::make_shared<std::promise<void>>();
        std::shared_future<void> Released = ReleasePromise->get_future().share();
        std::future<void> Entered = EnteredPromise->get_future();
        std::atomic<bool> ReleasedOnce{false};

        // Holds only shared state, so it can run after the Hold is gone.
        std::function<void()> Blocker() const
        {
            return [entered = EnteredPromise, enteredOnce = EnteredOnce, released = Released]
            {
                if (!enteredOnce->exchange(true))
                    entered->set_value();
                released.wait_for(kHoldTimeout);
            };
        }
        void Release()
        {
            if (!ReleasedOnce.exchange(true))
                ReleasePromise->set_value();
        }
        ~Hold() { Release(); }
    };

    // Holds each read of a file named `name` on the read queue's job, before its first try.
    static void HoldReadsOf(FileSystem::FileReadQueue& queue, const std::string& name, const Hold& hold)
    {
        queue.SetBeforeReadHookForTests(
            [name, block = hold.Blocker()](const FileSystem::FileRead& read)
            {
                if (read.Path->filename() == name)
                    block();
            });
    }

    // Puts `count` jobs on the pool that each hold a worker at `hold`; `running` counts the held workers.
    static void HoldWorkers(JobSystem::WorkStealingThreadPool& pool, size_t count, const Hold& hold,
                            const std::shared_ptr<std::atomic<int>>& running)
    {
        for (size_t i = 0; i < count; ++i)
            pool.EnqueueWork([running, block = hold.Blocker()] { running->fetch_add(1); block(); });
    }

    static bool AwaitAtLeast(const std::atomic<int>& count, int target)
    {
        const auto deadline = std::chrono::steady_clock::now() + kResultTimeout;
        while (count.load() < target && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return count.load() >= target;
    }

    // Stop() on a thread of its own; Returned is ready when Stop() returns.
    struct StopOnAThread
    {
        std::promise<void> ReturnedPromise;
        std::future<void> Returned = ReturnedPromise.get_future();
        std::thread Thread;

        explicit StopOnAThread(AssetIOService& service)
            : Thread([this, &service] { service.Stop(); ReturnedPromise.set_value(); })
        {
        }
        ~StopOnAThread() { Thread.join(); }
    };

    // Poll until enough queued reads were claimed to leave `target`
    // behind it, then report the depth actually observed. The deadline only
    // bounds a hang: callers assert on the returned depth, never on elapsed
    // time, so machine load can delay the claim without failing the test.
    size_t AwaitQueueDepth(size_t target)
    {
        const auto deadline = std::chrono::steady_clock::now() + kResultTimeout;
        size_t queued = service->GetQueuedReadCount();
        while (queued != target && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            queued = service->GetQueuedReadCount();
        }
        return queued;
    }

    // Poll until every decode-gate slot can be taken, then report how many could be. A chain
    // gives its slot back as it ends, just after OnFailure, so the deadline only bounds a slot
    // that is never given back.
    size_t AwaitFreeDecodeSlots(std::shared_ptr<AssetDecodeGate> gate = nullptr)
    {
        if (!gate)
            gate = service->GetDecodeGate();
        if (!gate)
            return 0;
        const auto deadline = std::chrono::steady_clock::now() + kResultTimeout;
        while (true)
        {
            size_t taken = 0;
            while (taken < gate->MaxWorkers() && gate->TryAcquire(AssetDecodeGate::Work::Other))
                ++taken;
            for (size_t released = 0; released < taken; ++released)
                gate->Release(AssetDecodeGate::Work::Other);
            if (taken == gate->MaxWorkers() || std::chrono::steady_clock::now() > deadline)
                return taken;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    // A request at `path` for texture work or other work; its decode runs `atDecode`, and a failure counts in
    // `failures`.
    static AssetIOService::ReadRequest CountedRequest(const std::filesystem::path& path, bool textureWork,
                                                      AssetLoadPriority priority,
                                                      const std::shared_ptr<std::atomic<int>>& failures,
                                                      std::function<void()> atDecode)
    {
        const std::string content = "counted";
        WriteFile(path, content);
        AssetIOService::ReadRequest request;
        request.Metadata = MakeMetadata(path, content.size(), textureWork ? AssetType::Texture : AssetType::Unknown);
        request.AssetGuid = request.Metadata.Guid;
        request.Priority = priority;
        request.ProcessData = [atDecode = std::move(atDecode)](ByteBuffer) -> SharedPtr<Asset>
        {
            atDecode();
            return SharedPtr<Asset>{};
        };
        request.OnFailure = [failures](const String&) { failures->fetch_add(1); };
        return request;
    }

    // Holds the one decode slot with a decode, queues `queued` Normal texture loads, then submits an Awaited
    // load of other work and frees the slot. Returns how many decodes ran before the Awaited load's decode,
    // the held one included; -1 when a load failed or did not decode in time.
    int DecodesBeforeAnAwaitedLoad(int queued)
    {
        const std::string tag = std::to_string(queued);
        auto decodes = std::make_shared<std::atomic<int>>(0);
        auto failures = std::make_shared<std::atomic<int>>(0);
        Hold decode;
        service->SubmitRead(CountedRequest(testDir / ("held_" + tag + ".bin"), false, AssetLoadPriority::Normal,
                                           failures, [decodes, block = decode.Blocker()]
                                           {
                                               decodes->fetch_add(1);
                                               block();
                                           }));
        if (decode.Entered.wait_for(kResultTimeout) != std::future_status::ready)
            return -1;
        for (int i = 0; i < queued; ++i)
            service->SubmitRead(CountedRequest(testDir / ("queued_" + tag + "_" + std::to_string(i) + ".bin"),
                                               true, AssetLoadPriority::Normal, failures,
                                               [decodes] { decodes->fetch_add(1); }));
        if (AwaitQueueDepth(static_cast<size_t>(queued)) != static_cast<size_t>(queued))
            return -1;

        auto decodesBefore = std::make_shared<std::promise<int>>();
        std::future<int> ranBefore = decodesBefore->get_future();
        service->SubmitRead(CountedRequest(testDir / ("critical_" + tag + ".bin"), false,
                                           AssetLoadPriority::Awaited, failures,
                                           [decodes, decodesBefore] { decodesBefore->set_value(decodes->fetch_add(1)); }));
        decode.Release();
        if (ranBefore.wait_for(kResultTimeout) != std::future_status::ready || !AwaitAtLeast(*decodes, queued + 2) ||
            failures->load() != 0)
            return -1;
        return ranBefore.get();
    }

    std::filesystem::path testDir;
    std::unique_ptr<JobSystem::WorkStealingThreadPool> jobSystem;
    std::unique_ptr<FileSystem::FileReadQueue> readQueue;
    std::unique_ptr<AssetIOService> service;
};

TEST_F(AssetIOServiceTest, ReadsFileBytesIntoDecodeJob)
{
    const std::string content = "This is a test asset file for AssetIOService.";
    const auto path = testDir / "test_asset.txt";
    WriteFile(path, content);

    CapturedRead capture;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(path, content.size()), capture));

    ASSERT_EQ(capture.Bytes.wait_for(kResultTimeout), std::future_status::ready);
    const Vector<uint8> data = capture.Bytes.get();
    ASSERT_EQ(data.size(), content.size());
    EXPECT_EQ(std::string(data.begin(), data.end()), content);
}

TEST_F(AssetIOServiceTest, AcceptsStaleMetadataFileSize)
{
    const std::string content = "stale-size tolerated because the on-disk size confirms the read";
    const auto path = testDir / "stale_size.bin";
    WriteFile(path, content);

    // Advisory size lies; the re-stat confirms the read and the request succeeds.
    CapturedRead capture;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(path, /*fileSize=*/1), capture));

    ASSERT_EQ(capture.Bytes.wait_for(kResultTimeout), std::future_status::ready);
    EXPECT_EQ(capture.Bytes.get().size(), content.size());
}

TEST_F(AssetIOServiceTest, RetryWindowToleratesLateFileAppearance)
{
    // Hot-reload rename/write tolerance: the file does not exist when the read
    // is claimed, and appears while the retry loop (5 x 10ms) is running.
    const std::string content = "appeared mid-retry";
    const auto path = testDir / "late_file.txt";

    CapturedRead capture;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(path, content.size()), capture));

    // Keep the write early in the ~40ms retry window (attempts at ~0/10/20/
    // 30/40ms): a 20ms delay left only the last two attempts as successes and
    // flaked under CPU contention (observed while a -j12 build ran).
    //
    // Write-temp-then-rename, the hot-reload pattern the retry window is
    // designed for: a plain create-then-write exposes an opened-but-empty
    // window, which the retry loop treats as a hard failure ("Asset data is
    // empty") in both the old and new read paths — reproduced under load.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const auto tmpPath = testDir / "late_file.txt.tmp";
    WriteFile(tmpPath, content);
    std::filesystem::rename(tmpPath, path);

    if (capture.Bytes.wait_for(kResultTimeout) != std::future_status::ready)
    {
        // Distinguish the two ways this can fail: the read resolved through
        // OnFailure (retry window missed / mid-write observation), or neither
        // callback fired at all (decode job never ran — a pool-side bug).
        if (capture.Failure.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
            FAIL() << "read resolved through OnFailure: " << capture.Failure.get();
        FAIL() << "neither ProcessData nor OnFailure resolved within timeout";
    }
    EXPECT_EQ(capture.Bytes.get().size(), content.size());
}

TEST_F(AssetIOServiceTest, ReadFailureResolvesOnFailure)
{
    const auto path = testDir / "never_exists.txt";

    CapturedRead capture;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(path, 16), capture));

    ASSERT_EQ(capture.Failure.wait_for(kResultTimeout), std::future_status::ready);
    const String error = capture.Failure.get();
    EXPECT_NE(error.find("Failed to read file"), String::npos) << "actual error: " << error;
    EXPECT_EQ(capture.Bytes.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);
}

TEST_F(AssetIOServiceTest, HigherPriorityReadsClaimedFirstUnderSaturatedQueue)
{
    // Occupy the gate's one slot with a read that the read queue holds until every level is queued.
    // Each released slot must admit them highest-priority-first, FIFO being irrelevant here.
    const auto gatePath = testDir / "gate_held.txt";
    WriteFile(gatePath, "gate");
    Hold gateRead;
    HoldReadsOf(*readQueue, gatePath.filename().string(), gateRead);
    CapturedRead gateCapture;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(gatePath, 4), gateCapture));
    ASSERT_EQ(AwaitQueueDepth(0), 0u) << "the gate read was never claimed";

    const std::string content = "priority probe";
    std::mutex orderMutex;
    std::vector<AssetLoadPriority> claimOrder;
    std::atomic<int> submitted{0};
    std::atomic<int> unexpectedFailures{0};

    const AssetLoadPriority priorities[] = {AssetLoadPriority::Low, AssetLoadPriority::Normal,
                                            AssetLoadPriority::High, AssetLoadPriority::Awaited};
    for (AssetLoadPriority priority : priorities)
    {
        const auto path = testDir / ("prio_" + std::to_string(static_cast<int>(priority)) + ".txt");
        WriteFile(path, content);

        AssetIOService::ReadRequest request;
        request.AssetGuid = GameEngine::GUID::Generate();
        request.Metadata = MakeMetadata(path, content.size());
        request.Priority = priority;
        request.ProcessData = [](ByteBuffer) -> SharedPtr<Asset> { return SharedPtr<Asset>{}; };
        request.OnSubmitted = [&orderMutex, &claimOrder, &submitted, priority](const JobSystem::TaskHandle&)
        {
            std::lock_guard<std::mutex> lock(orderMutex);
            claimOrder.push_back(priority);
            submitted.fetch_add(1);
        };
        request.OnFailure = [&unexpectedFailures](const String&) { unexpectedFailures.fetch_add(1); };
        service->SubmitRead(std::move(request));
    }
    EXPECT_EQ(service->GetQueuedReadCount(), 4u) << "a level was claimed before the gate read ended";
    gateRead.Release();

    const auto deadline = std::chrono::steady_clock::now() + kResultTimeout;
    while (submitted.load() < 4 && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    EXPECT_EQ(unexpectedFailures.load(), 0);
    std::lock_guard<std::mutex> lock(orderMutex);
    ASSERT_EQ(claimOrder.size(), 4u);
    EXPECT_EQ(claimOrder[0], AssetLoadPriority::Awaited);
    EXPECT_EQ(claimOrder[1], AssetLoadPriority::High);
    EXPECT_EQ(claimOrder[2], AssetLoadPriority::Normal);
    EXPECT_EQ(claimOrder[3], AssetLoadPriority::Low);
}

TEST_F(AssetIOServiceTest, StopFailsTheClaimedReadAndTheQueuedReadsOnce)
{
    // Occupy the gate's one slot with a read that the read queue holds until Stop() returns, queue
    // several reads behind it, then Stop(). Stop() takes back the claimed read and the queued
    // reads: each resolves once through OnFailure before Stop() returns, and none is claimed after.
    const auto gatePath = testDir / "gate_held.txt";
    WriteFile(gatePath, "gate");
    Hold gateRead;
    HoldReadsOf(*readQueue, gatePath.filename().string(), gateRead);
    CapturedRead gateCapture;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(gatePath, 4), gateCapture));

    const std::string content = "queued behind gate";
    std::atomic<int> failures{0};
    std::atomic<int> submissions{0};
    constexpr int kQueuedReads = 5;
    std::array<std::atomic<int>, kQueuedReads> failuresOf{};
    for (int i = 0; i < kQueuedReads; ++i)
    {
        const auto path = testDir / ("queued_" + std::to_string(i) + ".txt");
        WriteFile(path, content);

        AssetIOService::ReadRequest request;
        request.AssetGuid = GameEngine::GUID::Generate();
        request.Metadata = MakeMetadata(path, content.size());
        request.ProcessData = [](ByteBuffer) -> SharedPtr<Asset> { return SharedPtr<Asset>{}; };
        request.OnSubmitted = [&submissions](const JobSystem::TaskHandle&) { submissions.fetch_add(1); };
        request.OnFailure = [&failures, &failuresOf, i](const String&)
        {
            failures.fetch_add(1);
            failuresOf[static_cast<size_t>(i)].fetch_add(1);
        };
        service->SubmitRead(std::move(request));
    }

    ASSERT_EQ(AwaitQueueDepth(static_cast<size_t>(kQueuedReads)), static_cast<size_t>(kQueuedReads))
        << "the gate read must hold the slot with every other read still queued";
    const std::shared_ptr<AssetDecodeGate> gate = service->GetDecodeGate();
    service->Stop();
    gateRead.Release();

    // The claimed read resolved before Stop() returned.
    ASSERT_EQ(gateCapture.Failure.wait_for(std::chrono::milliseconds(0)), std::future_status::ready);
    EXPECT_EQ(failures.load() + submissions.load(), kQueuedReads)
        << "every queued read must resolve exactly once through one of the callbacks";
    EXPECT_EQ(submissions.load(), 0) << "reads queued behind the gate must not be claimed after Stop";
    for (const std::atomic<int>& failed : failuresOf)
        EXPECT_EQ(failed.load(), 1) << "a queued read did not fail exactly once";
    EXPECT_EQ(AwaitFreeDecodeSlots(gate), gate->MaxWorkers()) << "a slot was not given back";
}

// Stop takes back every load that does not run now: a load whose read is in flight, a load whose
// first step waits behind held workers and loads not yet admitted. Each fails once with the stop
// text before Stop returns, and none submits a decode, then or later. Stop waits for no read and no worker.
TEST_F(AssetIOServiceTest, StopTakesBackEveryChainWithEveryWorkerHeld)
{
    // Four workers: a decode gate of two slots, so one load reads, one waits for a worker, two wait for a slot.
    constexpr size_t kWorkers = 4;
    constexpr int kLoads = 4;
    auto pool = std::make_unique<JobSystem::WorkStealingThreadPool>(kWorkers);
    auto queue = std::make_unique<FileSystem::FileReadQueue>(*pool);
    auto loads = std::make_unique<AssetIOService>();
    loads->Start(*queue);

    const std::string content = "taken back";
    std::vector<std::filesystem::path> paths;
    for (int i = 0; i < kLoads; ++i)
    {
        paths.push_back(testDir / ("taken_back_" + std::to_string(i) + ".bin"));
        WriteFile(paths.back(), content);
    }
    CapturedRead captures[kLoads];
    const auto failures = [&captures]
    {
        int sum = 0;
        for (const CapturedRead& capture : captures)
            sum += capture.FailureCount->load();
        return sum;
    };
    const auto submissions = [&captures]
    {
        int sum = 0;
        for (const CapturedRead& capture : captures)
            sum += capture.SubmittedCount->load();
        return sum;
    };

    Hold read;
    Hold workers;
    auto heldWorkers = std::make_shared<std::atomic<int>>(0);
    HoldReadsOf(*queue, paths[0].filename().string(), read);
    loads->SubmitRead(MakeCapturedRequest(MakeMetadata(paths[0], content.size()), captures[0]));
    const bool readHeld = read.Entered.wait_for(kResultTimeout) == std::future_status::ready;
    HoldWorkers(*pool, kWorkers, workers, heldWorkers);
    const bool workersHeld = AwaitAtLeast(*heldWorkers, static_cast<int>(kWorkers));
    for (int i = 1; i < kLoads; ++i)
        loads->SubmitRead(MakeCapturedRequest(MakeMetadata(paths[i], content.size()), captures[i]));

    bool stopReturned = false;
    int failuresAtStop = 0;
    int submissionsAtStop = 0;
    {
        StopOnAThread stop(*loads);
        stopReturned = stop.Returned.wait_for(kResultTimeout) == std::future_status::ready;
        failuresAtStop = failures();
        submissionsAtStop = submissions();
        workers.Release();
        read.Release();
    }
    // The pool's shutdown runs every step and read continuation still queued.
    loads.reset();
    queue.reset();
    pool->Shutdown();

    EXPECT_TRUE(readHeld) << "the first load's read never reached the read queue";
    EXPECT_TRUE(workersHeld) << "the pool's workers were not all held";
    EXPECT_TRUE(stopReturned) << "Stop waited for a read in flight or a held worker";
    EXPECT_EQ(failuresAtStop, kLoads) << "Stop returned before every load failed";
    EXPECT_EQ(submissionsAtStop, 0) << "a load submitted its decode during Stop";
    EXPECT_EQ(failures(), kLoads) << "a load failed again after Stop";
    EXPECT_EQ(submissions(), 0) << "a load submitted its decode after Stop";
    for (CapturedRead& capture : captures)
    {
        EXPECT_EQ(capture.FailureCount->load(), 1);
        if (capture.Failure.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
        {
            EXPECT_NE(capture.Failure.get().find("AssetIOService stopped"), String::npos);
        }
    }
}

// A read that ends after Stop took its load back finds the load ended: no decode, no second callback.
TEST_F(AssetIOServiceTest, AReadThatEndsAfterStopRunsNoDecodeAndNoCallback)
{
    const std::string content = "read after stop";
    const auto path = testDir / "read_after_stop.bin";
    WriteFile(path, content);

    Hold read;
    HoldReadsOf(*readQueue, path.filename().string(), read);
    CapturedRead capture;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(path, content.size()), capture));
    const bool readHeld = read.Entered.wait_for(kResultTimeout) == std::future_status::ready;

    bool stopReturned = false;
    int failuresAtStop = 0;
    {
        StopOnAThread stop(*service);
        stopReturned = stop.Returned.wait_for(kResultTimeout) == std::future_status::ready;
        failuresAtStop = capture.FailureCount->load();
        read.Release();
    }
    // The pool's shutdown runs the read's continuation.
    service.reset();
    readQueue.reset();
    jobSystem->Shutdown();

    EXPECT_TRUE(readHeld) << "the read never reached the read queue";
    EXPECT_TRUE(stopReturned) << "Stop waited for the read in flight";
    EXPECT_EQ(failuresAtStop, 1) << "Stop returned before the load failed";
    EXPECT_EQ(capture.FailureCount->load(), 1) << "the read's end called back again";
    EXPECT_EQ(capture.SubmittedCount->load(), 0) << "the read's end submitted a decode";
    EXPECT_EQ(capture.Bytes.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout)
        << "the read's end ran the decode";
}

// A read that fails ends its load with the read's reason and gives back the load's decode-gate slot,
// so the next request is admitted. The read throws inside the read queue's job.
TEST_F(AssetIOServiceTest, AChainWhoseReadFailsReleasesItsSlotAndFailsTheLoad)
{
    const std::string content = "bytes nobody reads";
    const auto failingPath = testDir / "read_throws.bin";
    const auto nextPath = testDir / "after_the_failure.bin";
    WriteFile(failingPath, content);
    WriteFile(nextPath, content);
    readQueue->SetBeforeReadHookForTests(
        [](const FileSystem::FileRead& read)
        {
            if (read.Path->filename() == "read_throws.bin")
                throw std::runtime_error("the disk went away");
        });

    CapturedRead failing;
    CapturedRead next;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(failingPath, content.size()), failing));
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(nextPath, content.size()), next));

    ASSERT_EQ(failing.Failure.wait_for(kResultTimeout), std::future_status::ready) << "the failed read did not fail its load";
    const String error = failing.Failure.get();
    EXPECT_NE(error.find("Failed to read file"), String::npos) << error;
    EXPECT_NE(error.find("the disk went away"), String::npos) << error;
    EXPECT_EQ(failing.SubmittedCount->load(), 0);
    ASSERT_EQ(next.Bytes.wait_for(kResultTimeout), std::future_status::ready)
        << "the next request was not admitted after the failed read";
    EXPECT_EQ(AwaitFreeDecodeSlots(), service->GetDecodeGate()->MaxWorkers()) << "the failed read kept its slot";
    EXPECT_EQ(failing.FailureCount->load(), 1);
}

// The steps of a load name three batches: the asset with a file, then a file with an absent one, then
// nothing. Each step gets the last batch's results in its order; the decode gets the asset's bytes, the
// files the steps gave it, the absent file as absent, and the plan that the last step kept.
TEST_F(AssetIOServiceTest, AChainReadsTheFilesItsStepsNameAndTheDecodeGetsThem)
{
    const auto assetPath = testDir / "stepped.bin";
    const auto firstPath = testDir / "first_input.bin";
    const auto secondPath = testDir / "second_input.bin";
    const auto absentPath = testDir / "absent_input.bin";
    WriteFile(assetPath, "asset");
    WriteFile(firstPath, "first");
    WriteFile(secondPath, "second");

    struct Seen
    {
        String Asset, First, Second, Plan;
        bool AbsentIsAbsent = false;
        std::vector<size_t> FilesBeforeEachStep;
    };
    auto seen = std::make_shared<Seen>();
    auto decoded = std::make_shared<std::promise<void>>();
    std::future<void> decodedFuture = decoded->get_future();
    CapturedRead capture;
    AssetIOService::ReadRequest request = MakeCapturedRequest(MakeMetadata(assetPath, 5), capture);
    request.NextLoadStep = [=](AssetLoadState& state) -> AssetLoadStep
    {
        seen->FilesBeforeEachStep.push_back(state.Files.size());
        if (!state.AssetBytes)
            return {.ReadAsset = true, .Files = {{.Path = firstPath}}};
        if (state.Files.size() == 1)
        {
            state.GiveToDecode(firstPath, state.Files[0]);
            return {.Files = {{.Path = secondPath}, {.Path = absentPath}}};
        }
        seen->AbsentIsAbsent = state.Files[1].Status == FileSystem::FileReadStatus::Absent;
        state.GiveToDecode(secondPath, state.Files[0]);
        state.GiveToDecode(absentPath, state.Files[1]);
        state.Plan = String("the plan");
        return {};
    };
    request.ProcessData = [=](ByteBuffer data) -> SharedPtr<Asset>
    {
        ByteBuffer storage;
        const auto text = [&storage](const std::filesystem::path& path)
        {
            const ByteBuffer* bytes = ReadAssetDecodeInputFile({path, std::nullopt}, storage);
            return bytes ? String(bytes->begin(), bytes->end()) : String("<absent>");
        };
        seen->Asset = String(data.begin(), data.end());
        seen->First = text(firstPath);
        seen->Second = text(secondPath);
        seen->AbsentIsAbsent = seen->AbsentIsAbsent && ReadAssetDecodeInputFile({absentPath, std::nullopt}, storage) == nullptr;
        if (const std::any* plan = CurrentAssetDecodePlan(); plan && plan->type() == typeid(String))
            seen->Plan = std::any_cast<String>(*plan);
        decoded->set_value();
        return SharedPtr<Asset>{};
    };
    service->SubmitRead(std::move(request));

    ASSERT_EQ(decodedFuture.wait_for(kResultTimeout), std::future_status::ready) << "the load did not decode";
    EXPECT_EQ(seen->Asset, "asset");
    EXPECT_EQ(seen->First, "first");
    EXPECT_EQ(seen->Second, "second");
    EXPECT_TRUE(seen->AbsentIsAbsent);
    EXPECT_EQ(seen->Plan, "the plan");
    EXPECT_EQ(seen->FilesBeforeEachStep, (std::vector<size_t>{0, 1, 2})) << "a batch's results reached the next step";
    EXPECT_EQ(capture.FailureCount->load(), 0);
}

// A step names one file twice with two ranges: the next step gets both results, in the order it named them.
TEST_F(AssetIOServiceTest, AStepThatNamesOneFileTwiceGetsBothRanges)
{
    const auto path = testDir / "ranges.bin";
    WriteFile(path, "0123456789");
    auto ranges = std::make_shared<std::vector<String>>();
    CapturedRead capture;
    AssetIOService::ReadRequest request = MakeCapturedRequest(MakeMetadata(path, 10), capture);
    request.NextLoadStep = [ranges, path](AssetLoadState& state) -> AssetLoadStep
    {
        if (state.Files.empty())
            return {.Files = {{.Path = path, .Read = {.Offset = 6, .Bytes = 4}},
                              {.Path = path, .Read = {.Offset = 0, .Bytes = 4}}}};
        for (const FileSystem::FileReadResult& result : state.Files)
            ranges->push_back(String(result.Bytes.begin(), result.Bytes.end()));
        return {};
    };
    service->SubmitRead(std::move(request));

    ASSERT_EQ(capture.Bytes.wait_for(kResultTimeout), std::future_status::ready) << "the load did not decode";
    EXPECT_EQ(*ranges, (std::vector<String>{"6789", "0123"}));
    EXPECT_EQ(capture.FailureCount->load(), 0);
}

// A load whose steps name a fifth batch fails with the cap's reason and never decodes; the step that
// names it is the fifth step, after four batches.
TEST_F(AssetIOServiceTest, AChainPastFourBatchesFails)
{
    const auto assetPath = testDir / "many_batches.bin";
    WriteFile(assetPath, "asset");
    auto steps = std::make_shared<std::atomic<int>>(0);
    CapturedRead capture;
    AssetIOService::ReadRequest request = MakeCapturedRequest(MakeMetadata(assetPath, 5), capture);
    // Six steps would decode after five batches: only the cap fails the load.
    request.NextLoadStep = [steps, assetPath](AssetLoadState&) -> AssetLoadStep
    {
        if (steps->fetch_add(1) < static_cast<int>(kMaxBatchesPerLoad) + 1)
            return {.Files = {{.Path = assetPath}}};
        return {};
    };
    service->SubmitRead(std::move(request));

    ASSERT_EQ(capture.Failure.wait_for(kResultTimeout), std::future_status::ready) << "the fifth batch was read";
    const String error = capture.Failure.get();
    EXPECT_NE(error.find("more than 4 batches"), String::npos) << error;
    EXPECT_EQ(steps->load(), static_cast<int>(kMaxBatchesPerLoad) + 1);
    EXPECT_EQ(capture.SubmittedCount->load(), 0);
    EXPECT_EQ(AwaitFreeDecodeSlots(), service->GetDecodeGate()->MaxWorkers()) << "the failed load kept its slot";
}

// Stop takes back a chain whose second batch is being read: Stop returns while that read is held, the load
// fails once with the stopped reason, and the read that ends later runs no step and no decode.
TEST_F(AssetIOServiceTest, StopDuringALaterBatchFailsTheLoadOnceAndRunsNoFurtherStep)
{
    const auto assetPath = testDir / "two_batches.bin";
    const auto secondPath = testDir / "second_batch.bin";
    WriteFile(assetPath, "asset");
    WriteFile(secondPath, "second");
    Hold read;
    HoldReadsOf(*readQueue, "second_batch.bin", read);
    auto steps = std::make_shared<std::atomic<int>>(0);
    CapturedRead capture;
    AssetIOService::ReadRequest request = MakeCapturedRequest(MakeMetadata(assetPath, 5), capture);
    request.NextLoadStep = [steps, secondPath](AssetLoadState& state) -> AssetLoadStep
    {
        steps->fetch_add(1);
        if (!state.AssetBytes)
            return {.ReadAsset = true};
        if (state.Files.empty())
            return {.Files = {{.Path = secondPath}}};
        return {};
    };
    service->SubmitRead(std::move(request));
    ASSERT_EQ(read.Entered.wait_for(kResultTimeout), std::future_status::ready) << "the second batch was not read";
    {
        StopOnAThread stop(*service);
        ASSERT_EQ(stop.Returned.wait_for(kResultTimeout), std::future_status::ready) << "Stop waited for the held read";
        read.Release();
    }

    ASSERT_EQ(capture.Failure.wait_for(kResultTimeout), std::future_status::ready);
    EXPECT_EQ(capture.Failure.get(), "Asset read abandoned: AssetIOService stopped");
    // The queue's destructor and the pool's shutdown wait for the held read and its continuation.
    readQueue.reset();
    jobSystem->Shutdown();
    jobSystem.reset();
    EXPECT_EQ(steps->load(), 2) << "a step ran after Stop took the chain back";
    EXPECT_EQ(capture.FailureCount->load(), 1);
    EXPECT_EQ(capture.SubmittedCount->load(), 0);
    EXPECT_NE(capture.Bytes.wait_for(std::chrono::seconds(0)), std::future_status::ready);
}

// A cancel that lands while a later batch of a load is read ends the load there: the read stops, no further
// step and no decode run, the load fails once as cancelled, and its slot comes back.
TEST_F(AssetIOServiceTest, ACancelDuringALaterBatchFailsTheLoadOnceAndRunsNoFurtherStep)
{
    const auto assetPath = testDir / "cancelled_load.bin";
    const auto secondPath = testDir / "cancelled_batch.bin";
    WriteFile(assetPath, "asset");
    WriteFile(secondPath, "second");
    Hold read;
    HoldReadsOf(*readQueue, "cancelled_batch.bin", read);
    auto steps = std::make_shared<std::atomic<int>>(0);
    const AssetMetadata metadata = MakeMetadata(assetPath, 5);
    CapturedRead capture;
    AssetIOService::ReadRequest request = MakeCapturedRequest(metadata, capture);
    const auto cancel = std::make_shared<std::atomic<bool>>(false);
    request.CancelRequested = cancel;
    request.NextLoadStep = [steps, secondPath](AssetLoadState& state) -> AssetLoadStep
    {
        steps->fetch_add(1);
        if (!state.AssetBytes)
            return {.ReadAsset = true};
        if (state.Files.empty())
            return {.Files = {{.Path = secondPath}}};
        return {};
    };
    service->SubmitRead(std::move(request));
    ASSERT_EQ(read.Entered.wait_for(kResultTimeout), std::future_status::ready) << "the second batch was not read";

    cancel->store(true);
    EXPECT_FALSE(service->CancelRequest(metadata.Guid, cancel)) << "a claimed load is not in the queue";
    read.Release();

    ASSERT_EQ(capture.Failure.wait_for(kResultTimeout), std::future_status::ready) << "the cancelled load did not fail";
    EXPECT_NE(capture.Failure.get().find("cancelled"), String::npos);
    EXPECT_EQ(AwaitFreeDecodeSlots(), service->GetDecodeGate()->MaxWorkers()) << "a slot was not given back";
    EXPECT_EQ(steps->load(), 2) << "a step ran after the cancel";
    EXPECT_EQ(capture.FailureCount->load(), 1);
    EXPECT_EQ(capture.SubmittedCount->load(), 0);
}

// A step that throws fails its load once with the exception's text: no decode, the slot comes back, and the
// load queued behind it runs.
TEST_F(AssetIOServiceTest, ALoadStepThatThrowsFailsTheLoadOnceAndTheNextLoadRuns)
{
    const auto thrownPath = testDir / "thrown_step.bin";
    const auto nextPath = testDir / "after_thrown_step.bin";
    WriteFile(thrownPath, "asset");
    WriteFile(nextPath, "next");
    CapturedRead thrown;
    AssetIOService::ReadRequest request = MakeCapturedRequest(MakeMetadata(thrownPath, 5), thrown);
    request.NextLoadStep = [](AssetLoadState& state) -> AssetLoadStep
    {
        if (!state.AssetBytes)
            return {.ReadAsset = true};
        throw std::runtime_error("the second step failed");
    };
    CapturedRead next;
    service->SubmitRead(std::move(request));
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(nextPath, 4), next));

    ASSERT_EQ(thrown.Failure.wait_for(kResultTimeout), std::future_status::ready) << "the load did not fail";
    EXPECT_EQ(thrown.Failure.get(), "An asset load step threw: the second step failed");
    ASSERT_EQ(next.Bytes.wait_for(kResultTimeout), std::future_status::ready) << "the next load did not run";
    EXPECT_EQ(AwaitFreeDecodeSlots(), service->GetDecodeGate()->MaxWorkers()) << "a slot was not given back";
    EXPECT_EQ(thrown.FailureCount->load(), 1);
    EXPECT_EQ(thrown.SubmittedCount->load(), 0);
}

namespace
{
// One load on an inline pool whose step reads the facts of `path`, which the no-file mark forbids.
void LoadWithAStepThatReadsTheDisk(const std::filesystem::path& path)
{
    auto pool = std::make_unique<JobSystem::WorkStealingThreadPool>(0);
    auto queue = std::make_unique<FileSystem::FileReadQueue>(*pool);
    AssetIOService loads;
    loads.Start(*queue);
    AssetIOService::ReadRequest request;
    request.Metadata = MakeMetadata(path, 7);
    request.AssetGuid = request.Metadata.Guid;
    request.ProcessData = [](ByteBuffer) { return SharedPtr<Asset>{}; };
    request.NextLoadStep = [path](AssetLoadState& state)
    {
        (void)FileSystem::ReadFileFacts(path);
        return ReadTheAssetThenDecode(state);
    };
    loads.SubmitRead(std::move(request));
    loads.Stop();
    pool->Shutdown();
}
} // namespace

// A load step runs under the no-file mark: a step that reaches the disk asserts (Debug).
TEST(AssetIOServiceLoadStep, ALoadStepThatTouchesTheDiskAsserts)
{
#ifdef NDEBUG
    GTEST_SKIP() << "the mark asserts only where assert is live";
#endif
    // A death test re-runs this binary for its statement, so no thread of the parent is copied into it.
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const auto dir = TestUtils::MakeUniqueTempDirectory("asset_load_step_test");
    std::filesystem::create_directories(dir);
    WriteFile(dir / "touched.bin", "touched");
    EXPECT_DEATH(LoadWithAStepThatReadsTheDisk(dir / "touched.bin"),
                 "ReadFileFacts reads a file's facts inside a NoFileIoScope mark");
    std::filesystem::remove_all(dir);
}

// On an inline pool a load's steps, its batches of reads and its decode run on the caller, and the no-file
// mark covers only the steps: the reads and a decode that reads the disk run outside it.
TEST(AssetIOServiceLoadStep, AnInlineLoadRunsItsBatchesAndItsDecodeOnTheCallerOutsideTheMark)
{
    const auto dir = TestUtils::MakeUniqueTempDirectory("asset_load_inline_test");
    std::filesystem::create_directories(dir);
    const auto assetPath = dir / "asset.bin";
    const auto namedPath = dir / "named.bin";
    const auto decodeReads = dir / "decode_reads.bin";
    WriteFile(assetPath, "asset");
    WriteFile(namedPath, "named");
    WriteFile(decodeReads, "disk");
    struct Seen
    {
        std::vector<bool> StepOnCaller, StepUnderMark, ReadOnCaller, ReadUnderMark;
        String Named;
        bool DecodeOnCaller = false;
        bool DecodeUnderMark = true;
        bool DecodeReadTheDisk = false;
        int Failures = 0;
    };
    auto seen = std::make_shared<Seen>();
    const std::thread::id caller = std::this_thread::get_id();
    {
        JobSystem::WorkStealingThreadPool pool(0);
        auto reads = std::make_unique<FileSystem::FileReadQueue>(pool);
        reads->SetBeforeReadHookForTests(
            [seen, caller](const FileSystem::FileRead&)
            {
                seen->ReadOnCaller.push_back(std::this_thread::get_id() == caller);
                seen->ReadUnderMark.push_back(FileSystem::NoFileIoScope::IsOn());
            });
        AssetIOService loads;
        loads.Start(*reads);
        AssetIOService::ReadRequest request;
        request.Metadata = MakeMetadata(assetPath, 5);
        request.AssetGuid = request.Metadata.Guid;
        request.NextLoadStep = [seen, caller, namedPath](AssetLoadState& state) -> AssetLoadStep
        {
            seen->StepOnCaller.push_back(std::this_thread::get_id() == caller);
            seen->StepUnderMark.push_back(FileSystem::NoFileIoScope::IsOn());
            if (!state.AssetBytes)
                return {.ReadAsset = true};
            if (state.Files.empty())
                return {.Files = {{.Path = namedPath}}};
            seen->Named = String(state.Files[0].Bytes.begin(), state.Files[0].Bytes.end());
            return {};
        };
        request.ProcessData = [seen, caller, decodeReads](ByteBuffer) -> SharedPtr<Asset>
        {
            seen->DecodeOnCaller = std::this_thread::get_id() == caller;
            seen->DecodeUnderMark = FileSystem::NoFileIoScope::IsOn();
            seen->DecodeReadTheDisk = FileSystem::ReadFileFacts(decodeReads).has_value();
            return SharedPtr<Asset>{};
        };
        request.OnFailure = [seen](const String&) { ++seen->Failures; };
        loads.SubmitRead(std::move(request));
        loads.Stop();
        reads.reset();
        pool.Shutdown();
    }
    EXPECT_EQ(seen->StepOnCaller, (std::vector<bool>{true, true, true}));
    EXPECT_EQ(seen->StepUnderMark, (std::vector<bool>{true, true, true}));
    EXPECT_EQ(seen->ReadOnCaller, (std::vector<bool>{true, true})) << "the two batches were not read on the caller";
    EXPECT_EQ(seen->ReadUnderMark, (std::vector<bool>{false, false}));
    EXPECT_EQ(seen->Named, "named");
    EXPECT_TRUE(seen->DecodeOnCaller);
    EXPECT_FALSE(seen->DecodeUnderMark);
    EXPECT_TRUE(seen->DecodeReadTheDisk);
    EXPECT_EQ(seen->Failures, 0);
    std::filesystem::remove_all(dir);
}

// The service starts no thread of its own: a load runs as jobs on the pool and reads on the read queue. The
// read channel makes its one blocking thread (budget 1) on its first read, so a read runs before the first count.
// A thread of the operating system can end between two counts, so a count may fall.
TEST(AssetIOServiceLoadStep, AStartAndALoadStartNoThread)
{
    const auto dir = TestUtils::MakeUniqueTempDirectory("asset_load_threads_test");
    std::filesystem::create_directories(dir);
    const auto path = dir / "asset.bin";
    WriteFile(path, "asset");
    JobSystem::WorkStealingThreadPool pool(2, /*blockingThreadBudget=*/1);
    auto reads = std::make_unique<FileSystem::FileReadQueue>(pool);
    const FileSystem::FileRead warmUp{.Path = &path, .Bytes = FileSystem::FileRead::kToEnd};
    FileSystem::FileReadResult warmUpResult;
    std::promise<void> warmUpDone;
    reads->Submit(std::span<const FileSystem::FileRead>(&warmUp, 1),
                  std::span<FileSystem::FileReadResult>(&warmUpResult, 1), JobSystem::JobPriority::Normal, nullptr,
                  [&warmUpDone] { warmUpDone.set_value(); });
    ASSERT_EQ(warmUpDone.get_future().wait_for(kResultTimeout), std::future_status::ready);
    const size_t before = TestUtils::CountProcessThreads();
    if (before == 0)
        GTEST_SKIP() << "No thread census on this platform.";

    AssetIOService loads;
    loads.Start(*reads);
    EXPECT_LE(TestUtils::CountProcessThreads(), before) << "after Start";
    AssetIOService::ReadRequest request;
    request.Metadata = MakeMetadata(path, 5);
    request.AssetGuid = request.Metadata.Guid;
    auto decoded = std::make_shared<std::promise<size_t>>();
    std::future<size_t> bytes = decoded->get_future();
    request.ProcessData = [decoded](ByteBuffer data) -> SharedPtr<Asset>
    {
        decoded->set_value(data.Size());
        return SharedPtr<Asset>{};
    };
    loads.SubmitRead(std::move(request));
    ASSERT_EQ(bytes.wait_for(kResultTimeout), std::future_status::ready);
    EXPECT_EQ(bytes.get(), 5u);
    EXPECT_LE(TestUtils::CountProcessThreads(), before) << "after a load";

    loads.Stop();
    reads.reset();
    pool.Shutdown();
    std::filesystem::remove_all(dir);
}

// Stop waits for a step that runs now: the step that submits a decode is held inside OnSubmitted.
TEST_F(AssetIOServiceTest, StopWaitsForAStepThatIsRunning)
{
    const std::string content = "held in its step";
    const auto path = testDir / "held_step.bin";
    WriteFile(path, content);

    Hold step;
    CapturedRead capture;
    auto request = MakeCapturedRequest(MakeMetadata(path, content.size()), capture);
    request.OnSubmitted = [block = step.Blocker()](const JobSystem::TaskHandle&) { block(); };
    service->SubmitRead(std::move(request));
    const bool stepHeld = step.Entered.wait_for(kResultTimeout) == std::future_status::ready;

    bool returnedWhileHeld = true;
    bool returnedAfterRelease = false;
    {
        StopOnAThread stop(*service);
        returnedWhileHeld = stop.Returned.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready;
        step.Release();
        returnedAfterRelease = stop.Returned.wait_for(kResultTimeout) == std::future_status::ready;
    }

    EXPECT_TRUE(stepHeld) << "the load never submitted its decode";
    EXPECT_FALSE(returnedWhileHeld) << "Stop returned while a step ran";
    EXPECT_TRUE(returnedAfterRelease) << "Stop did not return after the step ended";
    EXPECT_EQ(capture.FailureCount->load(), 0) << "Stop took back a load whose step ran";
}

#if GE_DEBUG_INSTRUMENTATION
namespace
{
// The pool's one worker. While armed, the wake hook holds that worker once it leaves a wait, before it
// clears its idle bit, and holds the next other thread that wakes it, each with its blocker.
std::atomic<std::thread::id> g_PoolWorker{};
std::atomic<bool> g_WorkerHoldArmed{false};
std::function<void()> g_WorkerBlocker;
std::atomic<bool> g_EnqueueHoldArmed{false};
std::function<void()> g_EnqueueBlocker;

void HoldTheWorkerAndTheEnqueueThread(JobSystem::WorkStealingThreadPool::WakePoint point, size_t)
{
    using WakePoint = JobSystem::WorkStealingThreadPool::WakePoint;
    const bool onWorker = g_PoolWorker.load() == std::this_thread::get_id();
    if (point == WakePoint::BeforeIdleClear && onWorker && g_WorkerHoldArmed.exchange(false))
        g_WorkerBlocker();
    else if (point == WakePoint::AfterClaim && !onWorker && g_EnqueueHoldArmed.exchange(false))
        g_EnqueueBlocker();
}
} // namespace

// Stop does not return while a thread puts a claimed chain's first step on the pool: the owner destroys the pool
// after Stop. The hook holds that thread in EnqueueWork after it claimed the parked worker, and holds the worker
// until Stop returns: a worker whose wait times out runs a queued step without a wake.
TEST_F(AssetIOServiceTest, StopWaitsForAThreadThatPutsAChainStepOnThePool)
{
    auto pool = std::make_unique<JobSystem::WorkStealingThreadPool>(1);
    auto queue = std::make_unique<FileSystem::FileReadQueue>(*pool);
    auto loads = std::make_unique<AssetIOService>();
    loads->Start(*queue);

    const std::string content = "held in enqueue";
    const auto path = testDir / "held_in_enqueue.bin";
    WriteFile(path, content);
    std::promise<void> workerKnown;
    pool->EnqueueWork(
        [&workerKnown]
        {
            g_PoolWorker.store(std::this_thread::get_id());
            workerKnown.set_value();
        });
    workerKnown.get_future().wait();

    Hold parked;
    Hold enqueue;
    CapturedRead capture;
    g_WorkerBlocker = parked.Blocker();
    g_EnqueueBlocker = enqueue.Blocker();
    bool workerHeld = false;
    bool enqueueHeld = false;
    bool returnedWhileHeld = true;
    bool returnedAfterRelease = false;
    {
        const Tests::ScopedWakeHook hook(&HoldTheWorkerAndTheEnqueueThread);
        g_WorkerHoldArmed.store(true);
        workerHeld = parked.Entered.wait_for(kResultTimeout) == std::future_status::ready;
        g_EnqueueHoldArmed.store(true);
        std::thread loader(
            [&loads, &capture, &path, &content, this]
            { loads->SubmitRead(MakeCapturedRequest(MakeMetadata(path, content.size()), capture)); });
        enqueueHeld = enqueue.Entered.wait_for(kResultTimeout) == std::future_status::ready;
        {
            StopOnAThread stop(*loads);
            returnedWhileHeld = stop.Returned.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready;
            enqueue.Release();
            returnedAfterRelease = stop.Returned.wait_for(kResultTimeout) == std::future_status::ready;
        }
        parked.Release();
        loader.join();
    }
    g_WorkerHoldArmed.store(false);
    g_EnqueueHoldArmed.store(false);
    loads.reset();
    queue.reset();
    pool->Shutdown();

    EXPECT_TRUE(workerHeld) << "the pool's worker did not leave a wait";
    EXPECT_TRUE(enqueueHeld) << "the load's first step did not wake the parked worker";
    EXPECT_FALSE(returnedWhileHeld) << "Stop returned while a thread was putting a chain step on the pool";
    EXPECT_TRUE(returnedAfterRelease) << "Stop did not return after the thread left EnqueueWork";
    EXPECT_EQ(capture.FailureCount->load(), 1) << "Stop did not fail the load it took back exactly once";
    EXPECT_EQ(capture.SubmittedCount->load(), 0) << "a load submitted its decode after Stop";
}
#endif

// A load whose read the read queue's Submit cannot take (an allocation fails) fails once, also when Stop
// runs while its OnFailure runs: the step takes the chain back from Waiting before it ends it. The fault
// denies the first allocation on the pool's one worker after the worker arms it, which is in Submit.
TEST_F(AssetIOServiceTest, AReadSubmitThatThrowsFailsTheLoadOnceWhileStopRuns)
{
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    auto pool = std::make_unique<JobSystem::WorkStealingThreadPool>(1);
    auto queue = std::make_unique<FileSystem::FileReadQueue>(*pool);
    auto loads = std::make_unique<AssetIOService>();
    loads->Start(*queue);

    const std::string content = "submit throws";
    const auto path = testDir / "submit_throws.bin";
    const auto probePath = testDir / "queued_at_stop.bin";
    WriteFile(path, content);
    WriteFile(probePath, content);

    // A worker's first job builds its slab freelist producer: an allocation that the fault must not take.
    std::promise<void> warmed;
    pool->EnqueueWork([&warmed] { warmed.set_value(); });
    ASSERT_EQ(warmed.get_future().wait_for(kResultTimeout), std::future_status::ready);

    // The worker arms the fault after the load's first step is queued behind this job.
    Hold arm;
    GameEngine::Memory::Testing::ScopedAllocationFault* fault = nullptr;
    pool->EnqueueWork(
        [&fault, block = arm.Blocker()]
        {
            block();
            fault = new GameEngine::Memory::Testing::ScopedAllocationFault{
                0, 1, GameEngine::Memory::Testing::FaultRepeat::Once};
        });
    ASSERT_EQ(arm.Entered.wait_for(kResultTimeout), std::future_status::ready);

    Hold failure;
    CapturedRead capture;
    auto request = MakeCapturedRequest(MakeMetadata(path, content.size()), capture);
    request.OnFailure = [failurePromise = capture.FailurePromise, failureCount = capture.FailureCount,
                         block = failure.Blocker()](const String& error)
    {
        if (failureCount->fetch_add(1) != 0)
            return;
        failurePromise->set_value(error);
        block();
    };
    loads->SubmitRead(std::move(request));
    arm.Release();
    ASSERT_EQ(capture.Failure.wait_for(kResultTimeout), std::future_status::ready) << "the load did not fail";

    // Queued behind the slot that the failing load holds; Stop fails it after every chain it took back.
    CapturedRead probe;
    loads->SubmitRead(MakeCapturedRequest(MakeMetadata(probePath, content.size()), probe));
    int failuresAtStop = 0;
    bool stopReturned = false;
    {
        StopOnAThread stop(*loads);
        EXPECT_EQ(probe.Failure.wait_for(kResultTimeout), std::future_status::ready) << "Stop did not fail the queued load";
        failuresAtStop = capture.FailureCount->load();
        failure.Release();
        stopReturned = stop.Returned.wait_for(kResultTimeout) == std::future_status::ready;
    }

    std::promise<bool> fired;
    pool->EnqueueWork(
        [&fault, &fired]
        {
            fired.set_value(fault != nullptr && fault->Fired());
            delete fault;
        });
    const bool faultFired = fired.get_future().get();
    loads.reset();
    queue.reset();
    pool->Shutdown();

    EXPECT_TRUE(faultFired) << "no allocation on the worker was denied";
    EXPECT_NE(capture.Failure.get().find("threw"), String::npos);
    EXPECT_EQ(failuresAtStop, 1) << "Stop took back and failed a load whose step was ending it";
    EXPECT_TRUE(stopReturned) << "Stop did not return after the load ended";
    EXPECT_EQ(capture.SubmittedCount->load(), 0);
}

// Stop does not return while a step is inside the read queue's Submit: the owner destroys the queue
// after Stop. An inline pool runs the read inside Submit, so a held read holds the step there.
TEST_F(AssetIOServiceTest, StopWaitsForAStepInsideTheReadQueueSubmit)
{
    auto pool = std::make_unique<JobSystem::WorkStealingThreadPool>(0);
    auto queue = std::make_unique<FileSystem::FileReadQueue>(*pool);
    auto loads = std::make_unique<AssetIOService>();
    loads->Start(*queue);

    const std::string content = "held in submit";
    const auto path = testDir / "held_in_submit.bin";
    WriteFile(path, content);

    Hold read;
    CapturedRead capture;
    HoldReadsOf(*queue, path.filename().string(), read);
    std::thread loader([&loads, &capture, &path, &content, this]
                       { loads->SubmitRead(MakeCapturedRequest(MakeMetadata(path, content.size()), capture)); });
    const bool readHeld = read.Entered.wait_for(kResultTimeout) == std::future_status::ready;

    bool returnedWhileHeld = true;
    bool returnedAfterRelease = false;
    {
        StopOnAThread stop(*loads);
        returnedWhileHeld = stop.Returned.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready;
        read.Release();
        returnedAfterRelease = stop.Returned.wait_for(kResultTimeout) == std::future_status::ready;
    }
    loader.join();
    loads.reset();
    queue.reset();
    pool->Shutdown();

    EXPECT_TRUE(readHeld) << "the load's read never reached the read queue";
    EXPECT_FALSE(returnedWhileHeld) << "Stop returned while a step was inside the read queue's Submit";
    EXPECT_TRUE(returnedAfterRelease) << "Stop did not return after the step left Submit";
    EXPECT_EQ(capture.FailureCount->load(), 1) << "Stop did not fail the load it took back exactly once";
    EXPECT_EQ(capture.SubmittedCount->load(), 0) << "a load submitted its decode after Stop";
}

// Where load i of a nested set submits load i + 1: in its decode, or in its OnSubmitted callback,
// which runs inside the chain's step.
enum class NextLoadFrom
{
    Decode,
    Submitted,
};

struct NestedLoads
{
    int Decoded = 0; // decodes that got their own file's bytes
    int Failures = 0;
};

// Loads `depth` files on an inline pool, each submitted by the one before, under one outer SubmitRead.
// Runs on a thread of its own and ends the process when the loads do not end in kResultTimeout:
// a deadlock fails the run, it does not hang it.
static NestedLoads LoadNestedOnAnInlinePool(const std::filesystem::path& dir, int depth, NextLoadFrom from)
{
    std::vector<std::filesystem::path> paths;
    for (int level = 0; level < depth; ++level)
    {
        paths.push_back(dir / ("nested_" + std::to_string(level) + ".bin"));
        WriteFile(paths.back(), "level " + std::to_string(level));
    }

    std::promise<NestedLoads> finishedPromise;
    std::future<NestedLoads> finished = finishedPromise.get_future();
    std::thread loader(
        [&paths, &finishedPromise, depth, from]
        {
            auto pool = std::make_unique<JobSystem::WorkStealingThreadPool>(0);
            auto queue = std::make_unique<FileSystem::FileReadQueue>(*pool);
            auto loads = std::make_unique<AssetIOService>();
            loads->Start(*queue);

            NestedLoads result;
            std::function<void(int)> submit = [&](int level)
            {
                const std::string expected = "level " + std::to_string(level);
                const bool last = level + 1 == depth;
                AssetIOService::ReadRequest request;
                request.Metadata = MakeMetadata(paths[static_cast<size_t>(level)], expected.size());
                request.AssetGuid = request.Metadata.Guid;
                request.ProcessData = [&, level, expected, last](ByteBuffer data) -> SharedPtr<Asset>
                {
                    if (std::string(data.begin(), data.end()) == expected)
                        ++result.Decoded;
                    if (!last && from == NextLoadFrom::Decode)
                        submit(level + 1);
                    return SharedPtr<Asset>{};
                };
                request.OnSubmitted = [&, level, last](const JobSystem::TaskHandle&)
                {
                    if (!last && from == NextLoadFrom::Submitted)
                        submit(level + 1);
                };
                request.OnFailure = [&result](const String&) { ++result.Failures; };
                loads->SubmitRead(std::move(request));
            };
            // An inline pool runs every nested load before the outer SubmitRead returns.
            submit(0);
            const NestedLoads atReturn = result;
            loads->Stop();
            loads.reset();
            queue.reset();
            pool->Shutdown();
            finishedPromise.set_value(atReturn);
        });
    if (finished.wait_for(kResultTimeout) != std::future_status::ready)
    {
        std::fprintf(stderr, "nested loads on an inline pool did not end in %lld s: a deadlock\n",
                     static_cast<long long>(kResultTimeout.count()));
        std::_Exit(1);
    }
    loader.join();
    return finished.get();
}

// The decode of each load submits the next: the pool's inline depth bound defers the deep jobs and
// the outer frame runs them, so every load ends before the outer SubmitRead returns.
TEST_F(AssetIOServiceTest, NestedDecodesOnAnInlinePoolReadAtDepthEight)
{
    constexpr int kDepth = 8;
    const NestedLoads loads = LoadNestedOnAnInlinePool(testDir, kDepth, NextLoadFrom::Decode);
    EXPECT_EQ(loads.Decoded, kDepth) << "a nested load did not decode its own file's bytes";
    EXPECT_EQ(loads.Failures, 0);
}

// Forty levels pass the pool's inline depth bound many times over.
TEST_F(AssetIOServiceTest, NestedDecodesOnAnInlinePoolReadAtDepthForty)
{
    constexpr int kDepth = 40;
    const NestedLoads loads = LoadNestedOnAnInlinePool(testDir, kDepth, NextLoadFrom::Decode);
    EXPECT_EQ(loads.Decoded, kDepth) << "a nested load did not decode its own file's bytes";
    EXPECT_EQ(loads.Failures, 0);
}

// OnSubmitted runs inside the chain's step: a read it submits must not wait for a lock the step holds.
TEST_F(AssetIOServiceTest, ADecodeContinuationSubmittingAReadOnAnInlinePoolDoesNotDeadlock)
{
    const NestedLoads loads = LoadNestedOnAnInlinePool(testDir, 2, NextLoadFrom::Submitted);
    EXPECT_EQ(loads.Decoded, 2) << "the load submitted from OnSubmitted did not decode its file's bytes";
    EXPECT_EQ(loads.Failures, 0);
}

// A decode that gives back its slot admits the next request: with a gate of one slot, the second
// request waits at admission until the first decode ends, then loads.
TEST_F(AssetIOServiceTest, AReleasedDecodeSlotSubmitsTheNextAdmissibleRequest)
{
    const std::string content = "one slot";
    const auto firstPath = testDir / "holds_the_slot.bin";
    const auto nextPath = testDir / "waits_for_the_slot.bin";
    WriteFile(firstPath, content);
    WriteFile(nextPath, content);

    Hold decode;
    CapturedRead first;
    auto request = MakeCapturedRequest(MakeMetadata(firstPath, content.size()), first);
    request.ProcessData = [block = decode.Blocker()](ByteBuffer) -> SharedPtr<Asset>
    {
        block();
        return SharedPtr<Asset>{};
    };
    service->SubmitRead(std::move(request));
    ASSERT_EQ(decode.Entered.wait_for(kResultTimeout), std::future_status::ready) << "the first decode never ran";

    CapturedRead next;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(nextPath, content.size()), next));
    EXPECT_EQ(AwaitQueueDepth(1), 1u) << "the next request was admitted while the slot was held";
    decode.Release();

    ASSERT_EQ(next.Bytes.wait_for(kResultTimeout), std::future_status::ready)
        << "the released slot did not admit the next request";
    EXPECT_EQ(next.FailureCount->load(), 0);
}

// The decodes that run when the Awaited load of DecodesBeforeAnAwaitedLoad arrives: the fixture's one slot.
constexpr int kDecodesRunningAtArrival = 1;

// A waited-on load starts after at most the decodes that ran when it arrived, however many lower texture
// loads wait.
TEST_F(AssetIOServiceTest, AWaitedOnLoadStartsAfterOnlyTheDecodesThatRanWhenItArrived)
{
    for (const int queued : {8, 48})
    {
        const int ran = DecodesBeforeAnAwaitedLoad(queued);
        std::printf("[ order    ] %d decodes ran before the waited-on load, %d texture loads queued\n", ran, queued);
        EXPECT_GE(ran, 0) << "a load failed or did not decode in time";
        EXPECT_LE(ran, kDecodesRunningAtArrival) << "the waited-on load waited for queued texture loads";
    }
}

// Loads of one level start in the order they arrived, whichever kind of decode work each is: with one slot,
// a whole load runs between two others.
TEST_F(AssetIOServiceTest, LoadsOfOneLevelStartInArrivalOrderAcrossTheWorkKinds)
{
    constexpr int kLoads = 6;
    struct Order
    {
        std::mutex Mutex;
        std::vector<int> Decoded;
        std::atomic<int> Count{0};
    };
    auto order = std::make_shared<Order>();
    auto failures = std::make_shared<std::atomic<int>>(0);
    Hold decode;
    service->SubmitRead(CountedRequest(testDir / "held.bin", false, AssetLoadPriority::Normal, failures,
                                       [block = decode.Blocker()] { block(); }));
    ASSERT_EQ(decode.Entered.wait_for(kResultTimeout), std::future_status::ready) << "the held decode never ran";

    // Texture, other, texture, other: each kind arrives both first and behind the other.
    for (int i = 0; i < kLoads; ++i)
        service->SubmitRead(CountedRequest(testDir / ("load_" + std::to_string(i) + ".bin"), i % 2 == 0,
                                           AssetLoadPriority::Normal, failures,
                                           [order, i]
                                           {
                                               std::lock_guard<std::mutex> lock(order->Mutex);
                                               order->Decoded.push_back(i);
                                               order->Count.fetch_add(1);
                                           }));
    ASSERT_EQ(AwaitQueueDepth(kLoads), static_cast<size_t>(kLoads));
    decode.Release();

    ASSERT_TRUE(AwaitAtLeast(order->Count, kLoads)) << "the queued loads did not all decode";
    EXPECT_EQ(failures->load(), 0);
    std::lock_guard<std::mutex> lock(order->Mutex);
    EXPECT_EQ(order->Decoded, (std::vector<int>{0, 1, 2, 3, 4, 5}));
}

// A request that the decode gate does not admit is not read: its file reaches the read queue only
// after a slot is free.
TEST_F(AssetIOServiceTest, UnadmittedRequestsNeverReachTheReadQueue)
{
    const std::string content = "not yet";
    const auto firstPath = testDir / "admitted.bin";
    const std::array<std::filesystem::path, 2> waitingPaths{testDir / "waiting_0.bin", testDir / "waiting_1.bin"};
    WriteFile(firstPath, content);
    for (const auto& path : waitingPaths)
        WriteFile(path, content);

    auto seenMutex = std::make_shared<std::mutex>();
    auto seen = std::make_shared<std::vector<std::string>>();
    readQueue->SetBeforeReadHookForTests(
        [seenMutex, seen](const FileSystem::FileRead& read)
        {
            std::lock_guard<std::mutex> lock(*seenMutex);
            seen->push_back(read.Path->filename().string());
        });

    Hold decode;
    CapturedRead first;
    auto request = MakeCapturedRequest(MakeMetadata(firstPath, content.size()), first);
    request.ProcessData = [block = decode.Blocker()](ByteBuffer) -> SharedPtr<Asset>
    {
        block();
        return SharedPtr<Asset>{};
    };
    service->SubmitRead(std::move(request));
    ASSERT_EQ(decode.Entered.wait_for(kResultTimeout), std::future_status::ready) << "the first decode never ran";

    CapturedRead waiting[2];
    size_t index = 0;
    for (const auto& path : waitingPaths)
        service->SubmitRead(MakeCapturedRequest(MakeMetadata(path, content.size()), waiting[index++]));
    EXPECT_EQ(AwaitQueueDepth(2), 2u) << "a request was admitted while the slot was held";
    // A read that is wrongly queued reaches the hook in this time.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::vector<std::string> seenWhileHeld;
    {
        std::lock_guard<std::mutex> lock(*seenMutex);
        seenWhileHeld = *seen;
    }
    decode.Release();

    for (const auto& path : waitingPaths)
        EXPECT_EQ(std::count(seenWhileHeld.begin(), seenWhileHeld.end(), path.filename().string()), 0)
            << path.filename() << " was read before it was admitted";
    for (CapturedRead& capture : waiting)
        EXPECT_EQ(capture.Bytes.wait_for(kResultTimeout), std::future_status::ready) << "a waiting request never loaded";
}

TEST_F(AssetIOServiceTest, SubmitAfterStopFailsInline)
{
    service->Stop();

    const auto path = testDir / "after_stop.txt";
    WriteFile(path, "x");

    bool failed = false;
    AssetIOService::ReadRequest request;
    request.AssetGuid = GameEngine::GUID::Generate();
    request.Metadata = MakeMetadata(path, 1);
    request.ProcessData = [](ByteBuffer) -> SharedPtr<Asset> { return SharedPtr<Asset>{}; };
    request.OnFailure = [&failed](const String&) { failed = true; };
    service->SubmitRead(std::move(request));

    EXPECT_TRUE(failed) << "SubmitRead on a stopped service must fail the request inline";
}

TEST_F(AssetIOServiceTest, CancelRequestRemovesQueuedRead)
{
    // Occupy the gate's one slot with a read that the read queue holds until the cancel, queue a real
    // read behind it, then cancel the queued one: its OnFailure resolves inline on this thread and its
    // decode never runs.
    const auto gatePath = testDir / "gate_held.txt";
    WriteFile(gatePath, "gate");
    Hold gateRead;
    HoldReadsOf(*readQueue, gatePath.filename().string(), gateRead);
    CapturedRead gateCapture;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(gatePath, 4), gateCapture));
    ASSERT_EQ(AwaitQueueDepth(0), 0u) << "the gate read was never claimed";

    const std::string content = "queued then cancelled";
    const auto path = testDir / "cancel_queued.txt";
    WriteFile(path, content);

    const AssetMetadata metadata = MakeMetadata(path, content.size());
    CapturedRead capture;
    auto request = MakeCapturedRequest(metadata, capture);
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    request.CancelRequested = cancelFlag;
    service->SubmitRead(std::move(request));

    EXPECT_TRUE(service->CancelRequest(metadata.Guid, cancelFlag)) << "the read must still be queued behind the gate";
    gateRead.Release();

    ASSERT_EQ(capture.Failure.wait_for(std::chrono::milliseconds(0)), std::future_status::ready)
        << "queue removal must resolve OnFailure inline on the cancelling thread";
    EXPECT_NE(capture.Failure.get().find("cancelled"), String::npos);
    EXPECT_EQ(capture.Bytes.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout)
        << "a cancelled queued read must never reach ProcessData";
    EXPECT_EQ(capture.FailureCount->load(), 1);
    EXPECT_EQ(capture.SubmittedCount->load(), 0);

    // The service stays healthy for later reads.
    const std::string afterContent = "still serving";
    const auto afterPath = testDir / "after_cancel.txt";
    WriteFile(afterPath, afterContent);
    CapturedRead afterCapture;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(afterPath, afterContent.size()), afterCapture));
    ASSERT_EQ(afterCapture.Bytes.wait_for(kResultTimeout), std::future_status::ready);
    EXPECT_EQ(afterCapture.Bytes.get().size(), afterContent.size());
    EXPECT_EQ(AwaitFreeDecodeSlots(), service->GetDecodeGate()->MaxWorkers()) << "a slot was not given back";
}

TEST_F(AssetIOServiceTest, CancelRequestOnlyRemovesMatchingGeneration)
{
    // Generation identity: a stale canceller (holding an OLD load's flag for
    // the same GUID) must not withdraw a NEWER load's queued read — the
    // suppression discriminator on the newer load's callbacks is its own
    // (unset) flag, so a friendly-fire removal would both null the waiters
    // and mark the GUID suppressed. The read queue holds the gate read until the stale cancel.
    const auto gatePath = testDir / "gen_gate_held.txt";
    WriteFile(gatePath, "gate");
    Hold gateRead;
    HoldReadsOf(*readQueue, gatePath.filename().string(), gateRead);
    CapturedRead gateCapture;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(gatePath, 4), gateCapture));
    ASSERT_EQ(AwaitQueueDepth(0), 0u) << "the gate read was never claimed";

    const std::string content = "newer generation survives a stale cancel";
    const auto path = testDir / "gen_survivor.txt";
    WriteFile(path, content);

    const AssetMetadata metadata = MakeMetadata(path, content.size());
    CapturedRead capture;
    auto request = MakeCapturedRequest(metadata, capture);
    auto currentFlag = std::make_shared<std::atomic<bool>>(false);
    request.CancelRequested = currentFlag;
    service->SubmitRead(std::move(request));

    const auto staleFlag = std::make_shared<std::atomic<bool>>(true);
    EXPECT_EQ(service->GetQueuedReadCount(), 1u) << "the newer load's read must still be queued behind the gate";
    EXPECT_FALSE(service->CancelRequest(metadata.Guid, staleFlag))
        << "a stale generation's cancel must not touch the newer load's queued read";
    gateRead.Release();

    ASSERT_EQ(capture.Bytes.wait_for(kResultTimeout), std::future_status::ready)
        << "the newer load must still run to its decode continuation";
    EXPECT_EQ(capture.Bytes.get().size(), content.size());
}

TEST_F(AssetIOServiceTest, CancelledClaimedReadIsDiscardedBeforeDecodeSubmit)
{
    // A claimed read cannot be withdrawn from the queue, but its cancel stops the
    // read and discards it before the decode submission, through OnFailure. The
    // missing file keeps the read inside the ~50ms retry window, so the cancel lands
    // and the file appears after the claim. The observable contract is OnFailure
    // fires, ProcessData never does.
    const std::string content = "read completes, result discarded";
    const auto path = testDir / "cancel_claimed.txt";

    const AssetMetadata metadata = MakeMetadata(path, content.size());
    CapturedRead capture;
    auto request = MakeCapturedRequest(metadata, capture);
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    request.CancelRequested = cancelFlag;
    service->SubmitRead(std::move(request));

    ASSERT_EQ(AwaitQueueDepth(0), 0u) << "the read was never claimed";
    EXPECT_FALSE(service->CancelRequest(metadata.Guid, cancelFlag))
        << "a claimed read must not be withdrawable from the queue";
    cancelFlag->store(true, std::memory_order_release);

    const auto tmpPath = testDir / "cancel_claimed.txt.tmp";
    WriteFile(tmpPath, content);
    std::filesystem::rename(tmpPath, path); // read succeeds inside the retry window

    ASSERT_EQ(capture.Failure.wait_for(kResultTimeout), std::future_status::ready);
    EXPECT_NE(capture.Failure.get().find("cancelled"), String::npos);
    EXPECT_EQ(capture.Bytes.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout)
        << "a cancelled request must never submit its decode continuation";
}

// CancelRequest stops the read of a claimed chain: a read in its save window ends before its next try,
// though the cancel flag is not raised.
TEST_F(AssetIOServiceTest, CancelRequestStopsTheReadOfAClaimedChain)
{
    const auto path = testDir / "cancel_stops_the_read.bin"; // never written: each try fails
    Hold firstTry;
    auto tries = std::make_shared<std::atomic<int>>(0);
    readQueue->SetBeforeReadHookForTests(
        [tries, block = firstTry.Blocker()](const FileSystem::FileRead& read)
        {
            if (read.Path->filename() == "cancel_stops_the_read.bin" && tries->fetch_add(1) == 0)
                block();
        });
    const AssetMetadata metadata = MakeMetadata(path, 16);
    CapturedRead capture;
    auto request = MakeCapturedRequest(metadata, capture);
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    request.CancelRequested = cancelFlag;
    service->SubmitRead(std::move(request));
    ASSERT_EQ(firstTry.Entered.wait_for(kResultTimeout), std::future_status::ready) << "the read never started";

    EXPECT_FALSE(service->CancelRequest(metadata.Guid, cancelFlag)) << "a claimed read is not in the queue";
    firstTry.Release();

    ASSERT_EQ(capture.Failure.wait_for(kResultTimeout), std::future_status::ready);
    EXPECT_NE(capture.Failure.get().find("cancelled"), String::npos) << "the read ran its save window to the end";
    EXPECT_EQ(tries->load(), 1) << "the read was tried again after the cancel";
    EXPECT_EQ(capture.SubmittedCount->load(), 0);
}

TEST_F(AssetIOServiceTest, EmptyFileGetsOneRetryTickBeforeFailing)
{
    // Opened-mid-write tolerance: a truncate-then-write save can be observed
    // as an opened-but-empty file. The read gives the writer one retry tick
    // (10ms) before failing; content arriving within the tick is returned.
    const std::string content = "written after the empty observation";
    const auto path = testDir / "empty_then_written.txt";
    WriteFile(path, ""); // exists but empty (mid-write observation)

    CapturedRead capture;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(path, content.size()), capture));

    // Write-temp-then-rename immediately: if the reader already observed the
    // empty file, the retry tick picks the content up; if it has not claimed
    // yet, the first read simply succeeds. Atomic rename avoids a partial-
    // content observation (which would trip the size-mismatch check instead).
    const auto tmpPath = testDir / "empty_then_written.txt.tmp";
    WriteFile(tmpPath, content);
    std::filesystem::rename(tmpPath, path);

    if (capture.Bytes.wait_for(kResultTimeout) != std::future_status::ready)
    {
        if (capture.Failure.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
            FAIL() << "read resolved through OnFailure: " << capture.Failure.get();
        FAIL() << "neither ProcessData nor OnFailure resolved within timeout";
    }
    EXPECT_EQ(capture.Bytes.get().size(), content.size());

    // A file that stays empty past the tick still hard-fails.
    const auto emptyPath = testDir / "stays_empty.txt";
    WriteFile(emptyPath, "");
    CapturedRead emptyCapture;
    service->SubmitRead(MakeCapturedRequest(MakeMetadata(emptyPath, 8), emptyCapture));
    ASSERT_EQ(emptyCapture.Failure.wait_for(kResultTimeout), std::future_status::ready);
    EXPECT_NE(emptyCapture.Failure.get().find("empty"), String::npos);
}

namespace
{
// Texture decodes that block until released, standing in for decodes that run a
// cook for minutes while they hold the decode gate.
struct HeldCooks
{
    std::promise<void> Release;
    std::shared_future<void> Released = Release.get_future().share();
    std::atomic<int> Running{0};
    std::atomic<int> Peak{0};
    std::atomic<int> Finished{0};
};

// A decode that only reports that it ran.
struct DecodeSignal
{
    std::shared_ptr<std::promise<void>> Decoded = std::make_shared<std::promise<void>>();
    std::future<void> Done = Decoded->get_future();
};

SharedPtr<Asset> SignalDecoded(std::promise<void>& decoded)
{
    decoded.set_value();
    return SharedPtr<Asset>{};
}

SharedPtr<Asset> HoldLikeACook(HeldCooks& cooks)
{
    const int running = cooks.Running.fetch_add(1) + 1;
    int peak = cooks.Peak.load();
    while (running > peak && !cooks.Peak.compare_exchange_weak(peak, running))
    {
    }
    cooks.Released.wait();
    cooks.Running.fetch_sub(1);
    cooks.Finished.fetch_add(1);
    return SharedPtr<Asset>{};
}

bool AwaitCount(const std::atomic<int>& count, int target)
{
    const auto deadline = std::chrono::steady_clock::now() + kResultTimeout;
    while (count.load() < target && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return count.load() >= target;
}
} // namespace

// A decode the frame waits on (a material during scene resolve) must not queue
// behind texture decodes that hold the decode gate for a whole cook. More texture
// decodes are queued than the gate admits, and they hold until released: the
// material read must still be claimed, decoded and completed while they hold.
TEST(AssetIOServiceDecodeGate, ShortDecodeIsNotQueuedBehindTextureCooks)
{
    const auto testDir = TestUtils::MakeUniqueTempDirectory("asset_io_gate_test");
    std::filesystem::create_directories(testDir);
    {
        // Six workers: the gate admits four decodes at once, two of them textures.
        constexpr size_t kWorkers = 6;
        JobSystem::WorkStealingThreadPool pool(kWorkers);
        auto reads = std::make_unique<FileSystem::FileReadQueue>(pool);
        AssetIOService service;
        service.Start(*reads);

        HeldCooks cooks;
        constexpr int kTextureDecodes = 6;
        const std::string content = "texture source bytes";
        for (int i = 0; i < kTextureDecodes; ++i)
        {
            const auto path = testDir / ("cook_" + std::to_string(i) + ".png");
            WriteFile(path, content);
            AssetIOService::ReadRequest request;
            request.AssetGuid = GameEngine::GUID::Generate();
            request.Metadata = MakeMetadata(path, content.size(), AssetType::Texture);
            request.ProcessData = [&cooks](ByteBuffer) { return HoldLikeACook(cooks); };
            service.SubmitRead(std::move(request));
        }
        // Every check below runs after the release: an early return would leave the held decodes on a dead `cooks`.
        const bool cooksStarted = AwaitCount(cooks.Running, 2);

        const std::string materialContent = "material document";
        const auto materialPath = testDir / "frame_waits_on.material";
        WriteFile(materialPath, materialContent);
        DecodeSignal material;
        AssetIOService::ReadRequest request;
        request.AssetGuid = GameEngine::GUID::Generate();
        request.Metadata = MakeMetadata(materialPath, materialContent.size(), AssetType::Material);
        request.ProcessData = [decoded = material.Decoded](ByteBuffer) { return SignalDecoded(*decoded); };
        service.SubmitRead(std::move(request));

        const bool materialDecoded = material.Done.wait_for(kResultTimeout) == std::future_status::ready;
        const int cooksHeldMeanwhile = cooks.Running.load();
        cooks.Release.set_value();

        EXPECT_TRUE(cooksStarted) << "the texture decodes never started";
        EXPECT_TRUE(materialDecoded) << "the material decode queued behind " << cooksHeldMeanwhile
                                     << " texture decodes holding the gate";
        EXPECT_GT(cooksHeldMeanwhile, 0) << "the texture decodes must still hold while the material decodes";
        EXPECT_TRUE(AwaitCount(cooks.Finished, kTextureDecodes)) << "the held texture decodes never all ran";
        EXPECT_LE(cooks.Peak.load(), static_cast<int>(service.GetDecodeGate()->MaxTextureWorkers()))
            << "texture decodes took more of the gate than its texture share";

        service.Stop();
        reads.reset();
        pool.Shutdown();
    }
    std::filesystem::remove_all(testDir);
}

namespace
{
// Pool threads busy with one kind of asset work right now, and the most at once.
struct Occupancy
{
    void Enter()
    {
        const int now = Running.fetch_add(1) + 1;
        int peak = Peak.load();
        while (now > peak && !Peak.compare_exchange_weak(peak, now))
        {
        }
    }
    void Leave() { Running.fetch_sub(1); }

    std::atomic<int> Running{0};
    std::atomic<int> Peak{0};
};

// Texture decodes that run a large cook through the gate's TextureCookWorkers,
// every band holding until released, so the cooking threads and their helpers
// keep the texture share full. A decode counts as asset and texture work from
// start to end; a band counts only when a helper encodes it, since the cooking
// thread is its decode.
struct LargeCooks
{
    explicit LargeCooks(TextureCookWorkers& workers) : Workers(workers) {}

    TextureCookWorkers& Workers;
    Occupancy AssetWork;
    Occupancy TextureWork;
    std::promise<void> Release;
    std::shared_future<void> Released = Release.get_future().share();
    std::atomic<int> HelperBands{0};
    std::atomic<int> Failed{0};
    std::atomic<int> Finished{0};
};

bool EncodeHeldBand(LargeCooks& cooks, std::thread::id cookingThread)
{
    const bool onHelper = std::this_thread::get_id() != cookingThread;
    if (onHelper)
    {
        cooks.AssetWork.Enter();
        cooks.TextureWork.Enter();
        cooks.HelperBands.fetch_add(1);
    }
    cooks.Released.wait();
    if (onHelper)
    {
        cooks.TextureWork.Leave();
        cooks.AssetWork.Leave();
    }
    return true;
}

SharedPtr<Asset> CookLikeATextureDecode(LargeCooks& cooks)
{
    constexpr uint32 kBands = 32;
    cooks.AssetWork.Enter();
    cooks.TextureWork.Enter();
    const std::thread::id cookingThread = std::this_thread::get_id();
    if (!cooks.Workers.RunBands(kBands, [&cooks, cookingThread](uint32) { return EncodeHeldBand(cooks, cookingThread); },
                                {}))
        cooks.Failed.fetch_add(1);
    cooks.TextureWork.Leave();
    cooks.AssetWork.Leave();
    cooks.Finished.fetch_add(1);
    return SharedPtr<Asset>{};
}

SharedPtr<Asset> ShortDecode(Occupancy& assetWork, std::atomic<int>& decoded)
{
    assetWork.Enter();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assetWork.Leave();
    decoded.fetch_add(1);
    return SharedPtr<Asset>{};
}

void SubmitDecode(AssetIOService& service, const std::filesystem::path& path, AssetType type,
                  Function<SharedPtr<Asset>(ByteBuffer)> decode)
{
    const std::string content = "asset bytes";
    WriteFile(path, content);
    AssetIOService::ReadRequest request;
    request.AssetGuid = GameEngine::GUID::Generate();
    request.Metadata = MakeMetadata(path, content.size(), type);
    request.ProcessData = std::move(decode);
    service.SubmitRead(std::move(request));
}
} // namespace

// Large cooks spread their bands over helpers while short decodes keep arriving.
// The helpers take their slots from the decode gate, as texture decodes do, so
// while the cooks hold the whole texture share: the pool workers busy with asset
// work never pass the gate (two stay free for the frame), texture work never
// passes its share, and every short decode still runs, in the slots no cook holds.
TEST(AssetIOServiceDecodeGate, CookHelpersShareTheGateWithDecodes)
{
    const auto testDir = TestUtils::MakeUniqueTempDirectory("asset_io_gate_helpers_test");
    std::filesystem::create_directories(testDir);
    {
        // Eight workers: a gate of six slots, four of them for texture work.
        constexpr size_t kWorkers = 8;
        JobSystem::WorkStealingThreadPool pool(kWorkers);
        auto reads = std::make_unique<FileSystem::FileReadQueue>(pool);
        AssetIOService service;
        service.Start(*reads);
        const std::shared_ptr<AssetDecodeGate> gate = service.GetDecodeGate();
        ASSERT_NE(gate, nullptr);
        TextureCookWorkers workers(pool, gate);
        const int gateSize = static_cast<int>(gate->MaxWorkers());
        const int textureShare = static_cast<int>(gate->MaxTextureWorkers());

        LargeCooks cooks(workers);
        constexpr int kCooks = 3;
        for (int i = 0; i < kCooks; ++i)
            SubmitDecode(service, testDir / ("albedo_" + std::to_string(i) + ".png"), AssetType::Texture,
                         [&cooks](ByteBuffer) { return CookLikeATextureDecode(cooks); });
        // Every check below runs after the release: a held band left blocked would
        // hang the pool's shutdown instead of failing the test.
        const bool shareFilled = AwaitCount(cooks.TextureWork.Running, textureShare);

        constexpr int kShortDecodes = 24;
        std::atomic<int> decoded{0};
        for (int i = 0; i < kShortDecodes; ++i)
            SubmitDecode(service, testDir / ("short_" + std::to_string(i) + ".material"), AssetType::Material,
                         [&cooks, &decoded](ByteBuffer) { return ShortDecode(cooks.AssetWork, decoded); });
        const bool shortDecodesRan = AwaitCount(decoded, kShortDecodes);
        const int textureWorkMeanwhile = cooks.TextureWork.Running.load();
        cooks.Release.set_value();

        EXPECT_TRUE(shareFilled) << "the cooks never filled the texture share";
        EXPECT_TRUE(shortDecodesRan) << decoded.load() << " of " << kShortDecodes
                                     << " short decodes ran while the cooks held the texture share";
        EXPECT_EQ(textureWorkMeanwhile, textureShare) << "the cooks must still hold while the short decodes run";
        EXPECT_GT(cooks.HelperBands.load(), 0) << "no cook spread a band to a helper";
        EXPECT_TRUE(AwaitCount(cooks.Finished, kCooks)) << "the cooks never all finished";
        EXPECT_EQ(cooks.Failed.load(), 0);
        EXPECT_LE(cooks.TextureWork.Peak.load(), textureShare) << "texture work passed the gate's texture share";
        EXPECT_LE(cooks.AssetWork.Peak.load(), gateSize)
            << "asset work took " << cooks.AssetWork.Peak.load() << " of " << kWorkers
            << " pool workers: fewer than two were left to the frame";

        service.Stop();
        reads.reset();
        pool.Shutdown();
    }
    std::filesystem::remove_all(testDir);
}

namespace
{
constexpr int kQueuedNormalJobs = 16;

void QueueNormalJobs(JobSystem::WorkStealingThreadPool& pool, std::atomic<int>& queued, std::atomic<int>& started)
{
    for (int i = 0; i < kQueuedNormalJobs; ++i)
    {
        pool.EnqueueWork([&started] { started.fetch_add(1); });
        queued.fetch_add(1);
    }
}

// How many of the Normal jobs queued before a load's decode start before the decode's body. The load's
// last step queues them on the pool's one worker, then the chain queues the decode from that step job:
// no job starts before the step job ends, so only the decode's lane sets the order.
int NormalJobsStartedBeforeTheDecode(AssetLoadPriority priority, const std::filesystem::path& testDir)
{
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue reads(pool);
    AssetIOService service;
    service.Start(reads);
    std::atomic<int> normalQueued{0};
    std::atomic<int> normalStarted{0};
    std::atomic<int> queuedAtSubmit{-1};
    std::atomic<int> startedAtSubmit{-1};
    std::atomic<int> startedBeforeDecode{-1};

    const std::string content = "decode lane";
    const auto path = testDir / "decode_lane.bin";
    WriteFile(path, content);
    AssetIOService::ReadRequest request;
    request.AssetGuid = GameEngine::GUID::Generate();
    request.Metadata = MakeMetadata(path, content.size());
    request.Priority = priority;
    request.NextLoadStep = [&pool, &normalQueued, &normalStarted](AssetLoadState& state) -> AssetLoadStep
    {
        if (state.AssetBytes.has_value())
            QueueNormalJobs(pool, normalQueued, normalStarted);
        return ReadTheAssetThenDecode(state);
    };
    request.ProcessData = [&normalStarted, &startedBeforeDecode](ByteBuffer) -> SharedPtr<Asset>
    {
        startedBeforeDecode.store(normalStarted.load());
        return SharedPtr<Asset>{};
    };
    request.OnSubmitted = [&](const JobSystem::TaskHandle&)
    {
        queuedAtSubmit.store(normalQueued.load());
        startedAtSubmit.store(normalStarted.load());
    };
    service.SubmitRead(std::move(request));
    EXPECT_TRUE(Tests::WaitUntil(
        [&] { return startedBeforeDecode.load() >= 0 && normalStarted.load() == kQueuedNormalJobs; }, kResultTimeout))
        << "the decode or the queued Normal jobs never ran";
    EXPECT_EQ(queuedAtSubmit.load(), kQueuedNormalJobs) << "the Normal jobs were not all queued before the decode";
    EXPECT_EQ(startedAtSubmit.load(), 0) << "a Normal job started before the decode was queued";
    service.Stop();
    pool.Shutdown();
    return startedBeforeDecode.load();
}

// How many of the Normal jobs queued before a load start before the load's first step. The pool's one
// worker is held while the test queues the jobs and the load, so only the first step's lane sets the order.
int NormalJobsStartedBeforeTheFirstStep(AssetLoadPriority priority, const std::filesystem::path& testDir)
{
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue reads(pool);
    AssetIOService service;
    service.Start(reads);
    std::atomic<int> normalQueued{0};
    std::atomic<int> normalStarted{0};
    std::atomic<int> startedBeforeStep{-1};
    const std::string content = "first step lane";
    const auto path = testDir / "first_step_lane.bin";
    WriteFile(path, content);
    {
        Tests::HeldWorkers held(pool);
        QueueNormalJobs(pool, normalQueued, normalStarted);
        AssetIOService::ReadRequest request;
        request.AssetGuid = GameEngine::GUID::Generate();
        request.Metadata = MakeMetadata(path, content.size());
        request.Priority = priority;
        request.NextLoadStep = [&normalStarted, &startedBeforeStep](AssetLoadState& state) -> AssetLoadStep
        {
            if (!state.AssetBytes.has_value())
                startedBeforeStep.store(normalStarted.load());
            return ReadTheAssetThenDecode(state);
        };
        request.ProcessData = [](ByteBuffer) -> SharedPtr<Asset> { return SharedPtr<Asset>{}; };
        service.SubmitRead(std::move(request));
    }
    EXPECT_TRUE(Tests::WaitUntil(
        [&] { return startedBeforeStep.load() >= 0 && normalStarted.load() == kQueuedNormalJobs; }, kResultTimeout))
        << "the first step or the queued Normal jobs never ran";
    service.Stop();
    pool.Shutdown();
    return startedBeforeStep.load();
}

// The jobs that one load puts into each lane of a fresh pool: its first step, the step after its read and its
// decode. The read itself runs on the read queue's blocking threads.
struct LanePushes
{
    uint64 Awaited = 0;
    uint64 Normal = 0;
    uint64 Background = 0;
};

LanePushes LanePushesOfOneLoad(AssetLoadPriority priority, const std::filesystem::path& testDir)
{
    JobSystem::WorkStealingThreadPool pool(1);
    FileSystem::FileReadQueue reads(pool);
    AssetIOService service;
    service.Start(reads);
    const std::string content = "read lane";
    const auto path = testDir / "read_lane.bin";
    WriteFile(path, content);
    std::atomic<bool> decoded{false};
    AssetIOService::ReadRequest request;
    request.AssetGuid = GameEngine::GUID::Generate();
    request.Metadata = MakeMetadata(path, content.size());
    request.Priority = priority;
    request.ProcessData = [&decoded](ByteBuffer) -> SharedPtr<Asset>
    {
        decoded.store(true);
        return SharedPtr<Asset>{};
    };
    const auto before = pool.GetStatistics();
    service.SubmitRead(std::move(request));
    EXPECT_TRUE(Tests::WaitUntil([&decoded] { return decoded.load(); }, kResultTimeout)) << "the decode never ran";
    service.Stop();
    const auto after = pool.GetStatistics();
    pool.Shutdown();
    return {.Awaited = after.AwaitedPushes - before.AwaitedPushes,
            .Normal = after.GlobalPushes - before.GlobalPushes,
            .Background = after.BackgroundPushes - before.BackgroundPushes};
}
} // namespace

// A load something waits on decodes in the Awaited lane: the one worker takes the decode
// before any of the Normal jobs that were queued first.
TEST(AssetIOServiceDecodeLane, ALoadSomethingWaitsOnIsDecodedBeforeQueuedNormalWork)
{
    const auto testDir = TestUtils::MakeUniqueTempDirectory("asset_io_lane_test");
    std::filesystem::create_directories(testDir);
    EXPECT_EQ(NormalJobsStartedBeforeTheDecode(AssetLoadPriority::Awaited, testDir), 0);
    std::filesystem::remove_all(testDir);
}

// A load at any other level decodes in the Background lane, after the queued Normal jobs.
TEST(AssetIOServiceDecodeLane, AnyOtherLoadIsDecodedAfterQueuedNormalWork)
{
    const auto testDir = TestUtils::MakeUniqueTempDirectory("asset_io_lane_test");
    std::filesystem::create_directories(testDir);
    for (AssetLoadPriority priority : {AssetLoadPriority::Low, AssetLoadPriority::Normal, AssetLoadPriority::High})
        EXPECT_EQ(NormalJobsStartedBeforeTheDecode(priority, testDir), kQueuedNormalJobs)
            << "at " << AssetLoadPriorityToString(priority);
    std::filesystem::remove_all(testDir);
}

// A load something waits on starts its first step in the Awaited lane, before the queued Normal jobs.
TEST(AssetIOServiceDecodeLane, ALoadSomethingWaitsOnStartsBeforeQueuedNormalWork)
{
    const auto testDir = TestUtils::MakeUniqueTempDirectory("asset_io_lane_test");
    std::filesystem::create_directories(testDir);
    EXPECT_EQ(NormalJobsStartedBeforeTheFirstStep(AssetLoadPriority::Awaited, testDir), 0);
    std::filesystem::remove_all(testDir);
}

// A load at any other level starts its first step in the Background lane, after the queued Normal jobs.
TEST(AssetIOServiceDecodeLane, AnyOtherLoadStartsAfterQueuedNormalWork)
{
    const auto testDir = TestUtils::MakeUniqueTempDirectory("asset_io_lane_test");
    std::filesystem::create_directories(testDir);
    for (AssetLoadPriority priority : {AssetLoadPriority::Low, AssetLoadPriority::Normal, AssetLoadPriority::High})
        EXPECT_EQ(NormalJobsStartedBeforeTheFirstStep(priority, testDir), kQueuedNormalJobs)
            << "at " << AssetLoadPriorityToString(priority);
    std::filesystem::remove_all(testDir);
}

// A load something waits on reads in the Awaited lane: its first step, the step after its read and its decode go
// into the Awaited lane, and nothing into the other two.
TEST(AssetIOServiceReadLane, ALoadSomethingWaitsOnPutsEveryJobInTheAwaitedLane)
{
    const auto testDir = TestUtils::MakeUniqueTempDirectory("asset_io_lane_test");
    std::filesystem::create_directories(testDir);
    const LanePushes pushes = LanePushesOfOneLoad(AssetLoadPriority::Awaited, testDir);
    EXPECT_EQ(pushes.Awaited, 3u);
    EXPECT_EQ(pushes.Normal, 0u);
    EXPECT_EQ(pushes.Background, 0u);
    std::filesystem::remove_all(testDir);
}

// A Normal load reads in the Background lane: its first step, the step after its read and its decode go into the
// Background lane, and nothing into the other two.
TEST(AssetIOServiceReadLane, ANormalLoadPutsEveryJobInTheBackgroundLane)
{
    const auto testDir = TestUtils::MakeUniqueTempDirectory("asset_io_lane_test");
    std::filesystem::create_directories(testDir);
    const LanePushes pushes = LanePushesOfOneLoad(AssetLoadPriority::Normal, testDir);
    EXPECT_EQ(pushes.Awaited, 0u);
    EXPECT_EQ(pushes.Normal, 0u);
    EXPECT_EQ(pushes.Background, 3u);
    std::filesystem::remove_all(testDir);
}
