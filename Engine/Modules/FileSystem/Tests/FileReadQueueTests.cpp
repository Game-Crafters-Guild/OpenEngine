#include <gtest/gtest.h>

#include "FileSystem/FileIdentity.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "Types/Fnv1a.h"
#include "OpenDescriptors.h"
#include "TestTempDir.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <optional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{

using GameEngine::FileSystem::FileFacts;
using GameEngine::FileSystem::FileRead;
using GameEngine::FileSystem::FileReadQueue;
using GameEngine::FileSystem::FileReadResult;
using GameEngine::FileSystem::FileReadStatus;
using GameEngine::FileSystem::ReadFileFacts;
using GameEngine::FileSystem::ReadRetry;
using GameEngine::FileSystem::ReadWant;
using JobSystem::JobPriority;

constexpr std::chrono::seconds kPatience{10};

// Holds every read that calls Hold until Release.
struct ReadGate
{
    std::mutex Mutex;
    std::condition_variable Changed;
    bool Open = false;
    int Held = 0;

    void Hold()
    {
        std::unique_lock lock(Mutex);
        ++Held;
        Changed.notify_all();
        // A bounded wait: a test that fails before Release must not hang the job system's destructor.
        if (!Changed.wait_for(lock, kPatience, [this] { return Open; }))
            ADD_FAILURE() << "a held read was never released";
    }

    bool WaitHeld(int count)
    {
        std::unique_lock lock(Mutex);
        return Changed.wait_for(lock, kPatience, [this, count] { return Held >= count; });
    }

    void Release()
    {
        std::lock_guard lock(Mutex);
        Open = true;
        Changed.notify_all();
    }
};

using Name = std::string;

// Owns the reads and the result slots of each batch it submits until the test ends, and keeps the results
// each continuation saw, by the batch's name, one entry per call.
struct Completions
{
    struct Batch
    {
        std::vector<FileRead> Reads;
        std::vector<FileReadResult> Results;
    };

    std::mutex Mutex;
    std::condition_variable Changed;
    std::deque<Batch> Batches; // under Mutex; a deque keeps each batch in place while more are added
    std::multimap<std::string, std::vector<FileReadResult>> Done;

    void Submit(FileReadQueue& queue, std::vector<FileRead> reads, JobPriority priority,
                std::shared_ptr<const std::atomic<bool>> cancel, const Name& name)
    {
        Batch* batch = nullptr;
        {
            std::lock_guard lock(Mutex);
            batch = &Batches.emplace_back();
        }
        batch->Reads = std::move(reads);
        batch->Results.resize(batch->Reads.size());
        queue.Submit(batch->Reads, batch->Results, priority, std::move(cancel),
                     [this, batch, name] { Finish(name, *batch); });
    }

    void Finish(const Name& name, Batch& batch)
    {
        std::lock_guard lock(Mutex);
        Done.emplace(name, std::move(batch.Results));
        Changed.notify_all();
    }

    bool WaitFor(std::size_t count)
    {
        std::unique_lock lock(Mutex);
        return Changed.wait_for(lock, kPatience, [this, count] { return Done.size() >= count; });
    }

    std::vector<FileReadStatus> Statuses(const std::string& name)
    {
        std::lock_guard lock(Mutex);
        EXPECT_EQ(Done.count(name), 1u) << name;
        std::vector<FileReadStatus> statuses;
        if (const auto it = Done.find(name); it != Done.end())
            for (const FileReadResult& result : it->second)
                statuses.push_back(result.Status);
        return statuses;
    }
};

class FileReadQueueTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Root = std::filesystem::temp_directory_path() /
                 ("GE-FileReadQueue-" + std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()) +
                  "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(m_Root);
    }

    void TearDown() override
    {
        std::error_code error;
        std::filesystem::remove_all(GameEngine::FileSystem::ExtendedLengthPath(m_Root), error);
    }

    FileRead MakeRead(const std::string& name, const std::string& bytes = "0123456789")
    {
        const std::filesystem::path path = m_Root / name;
        std::ofstream(path, std::ios::binary) << bytes;
        return FileRead{&m_Paths.emplace_back(path), 0, bytes.size()};
    }

    std::filesystem::path m_Root;
    std::deque<std::filesystem::path> m_Paths; // the paths the reads point to, in place until the test ends
};

std::string Text(const FileReadResult& result)
{
    return std::string(reinterpret_cast<const char*>(result.Bytes.Data()), result.Bytes.Size());
}

TEST_F(FileReadQueueTest, EachReadOfABatchEndsWithItsOwnResult)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(2);
    FileReadQueue queue(pool);
    FileRead range = MakeRead("range");
    range.Offset = 2;
    range.Bytes = 5;
    FileRead pastTheEnd = range;
    pastTheEnd.Offset = 8;
    const FileRead absent{&m_Paths.emplace_back(m_Root / "absent"), 0, 4};

    completions.Submit(queue, {range, pastTheEnd, absent}, JobPriority::Normal, nullptr, Name("batch"));

    ASSERT_TRUE(completions.WaitFor(1));
    const std::vector<FileReadResult>& results = completions.Done.find("batch")->second;
    ASSERT_EQ(results.size(), 3u);
    EXPECT_EQ(results[0].Status, FileReadStatus::Complete);
    EXPECT_EQ(Text(results[0]), "23456");
    EXPECT_EQ(results[1].Status, FileReadStatus::Failed);
    EXPECT_NE(results[1].Error.find("Short read"), std::string::npos) << results[1].Error;
    EXPECT_EQ(results[1].Bytes.Size(), 0u);
    EXPECT_EQ(results[2].Status, FileReadStatus::Absent);
}

TEST_F(FileReadQueueTest, AFolderAtAPathLongerThan260CharactersReadsAsFailedNotAbsent)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(2);
    FileReadQueue queue(pool);
    const std::filesystem::path folder = GameEngine::TestUtils::FolderOfLength(m_Root, 300);
    ASSERT_TRUE(std::filesystem::create_directories(GameEngine::FileSystem::ExtendedLengthPath(folder)));
    const FileRead read{&m_Paths.emplace_back(folder), 0, 4};

    completions.Submit(queue, {read}, JobPriority::Normal, nullptr, Name("folder"));

    ASSERT_TRUE(completions.WaitFor(1));
    EXPECT_EQ(completions.Statuses("folder"), std::vector<FileReadStatus>{FileReadStatus::Failed});
}

TEST_F(FileReadQueueTest, AReadThatThrowsEndsFailedWithItsReasonAndTheBatchContinuesOnce)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(2);
    FileReadQueue queue(pool);
    queue.SetBeforeReadHookForTests(
        [](const FileRead& read)
        {
            if (read.Path->filename() == "throws")
                throw std::runtime_error("the device went away");
        });

    completions.Submit(queue, {MakeRead("before"), MakeRead("throws"), MakeRead("after")}, JobPriority::Normal,
                       nullptr, Name("batch"));

    ASSERT_TRUE(completions.WaitFor(1));
    EXPECT_EQ(completions.Statuses("batch"),
              (std::vector<FileReadStatus>{FileReadStatus::Complete, FileReadStatus::Failed, FileReadStatus::Complete}));
    const std::vector<FileReadResult>& results = completions.Done.find("batch")->second;
    EXPECT_NE(results[1].Error.find("the device went away"), std::string::npos) << results[1].Error;
    EXPECT_NE(results[1].Error.find("/throws"), std::string::npos) << results[1].Error;
    EXPECT_EQ(Text(results[2]), "0123456789");
}

// The read itself throws: a sparse file larger than any allocation leaves no buffer for its bytes.
TEST_F(FileReadQueueTest, AReadThatThrowsWhileReadingEndsFailedAndTheBatchContinues)
{
    FileRead huge = MakeRead("huge");
    huge.Bytes = FileRead::kToEnd;
    constexpr std::uintmax_t kSparseFileBytes = std::uintmax_t{1} << 52; // 4 PiB
    std::error_code error;
    std::filesystem::resize_file(*huge.Path, kSparseFileBytes, error);
    if (error)
        GTEST_SKIP() << "the file system made no sparse file of 4 PiB: " << error.message();
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(2);
    FileReadQueue queue(pool);

    completions.Submit(queue, {huge, MakeRead("after")}, JobPriority::Normal, nullptr, Name("batch"));

    ASSERT_TRUE(completions.WaitFor(1));
    EXPECT_EQ(completions.Statuses("batch"),
              (std::vector<FileReadStatus>{FileReadStatus::Failed, FileReadStatus::Complete}));
    const std::vector<FileReadResult>& results = completions.Done.find("batch")->second;
    EXPECT_NE(results[0].Error.find("/huge threw"), std::string::npos) << results[0].Error;
}

// More batches throw than reads run at once, with an exception that is not a std::exception.
TEST_F(FileReadQueueTest, BatchesAfterReadsThatThrowAreStillRead)
{
    struct NotAStdException
    {
    };
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(2);
    FileReadQueue queue(pool);
    queue.SetBeforeReadHookForTests(
        [](const FileRead& read)
        {
            if (read.Path->filename() != "later")
                throw NotAStdException{};
        });

    for (const char* name : {"throws1", "throws2", "throws3"})
        completions.Submit(queue, {MakeRead(name)}, JobPriority::Normal, nullptr, Name(name));
    completions.Submit(queue, {MakeRead("later")}, JobPriority::Normal, nullptr, Name("later"));

    ASSERT_TRUE(completions.WaitFor(4));
    for (const char* name : {"throws1", "throws2", "throws3"})
        EXPECT_EQ(completions.Statuses(name), std::vector<FileReadStatus>{FileReadStatus::Failed}) << name;
    EXPECT_EQ(completions.Statuses("later"), std::vector<FileReadStatus>{FileReadStatus::Complete});
}

TEST_F(FileReadQueueTest, AReadToTheEndTakesEveryByteFromItsOffset)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(1);
    FileReadQueue queue(pool);
    FileRead whole = MakeRead("whole");
    whole.Bytes = FileRead::kToEnd;
    FileRead tail = whole;
    tail.Offset = 6;
    FileRead atTheEnd = whole;
    atTheEnd.Offset = 10;
    FileRead pastTheEnd = whole;
    pastTheEnd.Offset = 11;

    completions.Submit(queue, {whole, tail, atTheEnd, pastTheEnd}, JobPriority::Normal, nullptr, Name("batch"));

    ASSERT_TRUE(completions.WaitFor(1));
    const std::vector<FileReadResult>& results = completions.Done.find("batch")->second;
    ASSERT_EQ(results.size(), 4u);
    EXPECT_EQ(results[0].Status, FileReadStatus::Complete);
    EXPECT_EQ(Text(results[0]), "0123456789");
    EXPECT_EQ(results[1].Status, FileReadStatus::Complete);
    EXPECT_EQ(Text(results[1]), "6789");
    EXPECT_EQ(results[2].Status, FileReadStatus::Complete);
    EXPECT_EQ(results[2].Bytes.Size(), 0u);
    EXPECT_EQ(results[3].Status, FileReadStatus::Failed);
    EXPECT_NE(results[3].Error.find("Short read"), std::string::npos) << results[3].Error;
}

TEST_F(FileReadQueueTest, BatchesAreReadByPriorityThenInTheOrderSubmitted)
{
    Completions completions;
    ReadGate first;
    ReadGate second;
    std::mutex orderMutex;
    std::vector<std::string> order;
    ::JobSystem::WorkStealingThreadPool pool(2);
    FileReadQueue queue(pool);
    queue.SetBeforeReadHookForTests(
        [&](const FileRead& read)
        {
            const std::string name = read.Path->filename().string();
            if (name == "first")
                first.Hold();
            else if (name == "second")
                second.Hold();
            else
            {
                std::lock_guard lock(orderMutex);
                order.push_back(name);
            }
        });
    // Both reads at once are held, so every later batch waits in the queue.
    completions.Submit(queue, {MakeRead("first")}, JobPriority::Background, nullptr, Name("first"));
    completions.Submit(queue, {MakeRead("second")}, JobPriority::Background, nullptr, Name("second"));
    ASSERT_TRUE(first.WaitHeld(1));
    ASSERT_TRUE(second.WaitHeld(1));
    for (const char* name : {"background1", "background2", "background3"})
        completions.Submit(queue, {MakeRead(name)}, JobPriority::Background, nullptr, Name(name));
    completions.Submit(queue, {MakeRead("normal")}, JobPriority::Normal, nullptr, Name("normal"));
    completions.Submit(queue, {MakeRead("awaited")}, JobPriority::Awaited, nullptr, Name("awaited"));

    // One read slot frees: the queued batches pass through it one at a time.
    second.Release();
    ASSERT_TRUE(completions.WaitFor(6));
    first.Release();
    ASSERT_TRUE(completions.WaitFor(7));

    EXPECT_EQ(order, (std::vector<std::string>{"awaited", "normal", "background1", "background2", "background3"}));
}

TEST_F(FileReadQueueTest, NoMoreThanTwoReadsRunAtOnceAndNoneOnAComputeWorker)
{
    constexpr std::size_t kBatches = 24;
    Completions completions;
    std::atomic<int> running{0};
    std::atomic<int> mostAtOnce{0};
    std::atomic<bool> onAComputeWorker{false};
    ::JobSystem::WorkStealingThreadPool pool(4);
    FileReadQueue queue(pool);
    queue.SetBeforeReadHookForTests(
        [&](const FileRead&)
        {
            const int now = running.fetch_add(1) + 1;
            int most = mostAtOnce.load();
            while (now > most && !mostAtOnce.compare_exchange_weak(most, now))
            {
            }
            if (::JobSystem::WorkStealingThreadPool::IsComputeWorkerOf(&pool))
                onAComputeWorker = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            running.fetch_sub(1);
        });
    const FileRead read = MakeRead("file");

    for (std::size_t batch = 0; batch < kBatches; ++batch)
        completions.Submit(queue, {read}, JobPriority::Normal, nullptr, Name(std::to_string(batch)));

    ASSERT_TRUE(completions.WaitFor(kBatches));
    EXPECT_EQ(mostAtOnce.load(), 2);
    EXPECT_FALSE(onAComputeWorker.load());
}

TEST_F(FileReadQueueTest, ACancelledBatchEndsOnceAndReadsNoFileAfterTheFlag)
{
    Completions completions;
    ReadGate held;
    std::atomic<bool> readTheCancelledBatch{false};
    auto cancelBeforeTheRead = std::make_shared<std::atomic<bool>>(false);
    auto cancelDuringTheRead = std::make_shared<std::atomic<bool>>(false);
    {
        ::JobSystem::WorkStealingThreadPool pool(2);
        FileReadQueue queue(pool);
        queue.SetBeforeReadHookForTests(
            [&](const FileRead& read)
            {
                const std::string name = read.Path->filename().string();
                if (name.starts_with("held"))
                    held.Hold();
                else if (name.starts_with("before"))
                    readTheCancelledBatch = true;
                else if (name == "during1")
                    cancelDuringTheRead->store(true);
            });
        completions.Submit(queue, {MakeRead("held1")}, JobPriority::Normal, nullptr, Name("held1"));
        completions.Submit(queue, {MakeRead("held2")}, JobPriority::Normal, nullptr, Name("held2"));
        ASSERT_TRUE(held.WaitHeld(2));
        completions.Submit(queue, {MakeRead("before1"), MakeRead("before2")}, JobPriority::Normal,
                           cancelBeforeTheRead, Name("before"));
        completions.Submit(queue, {MakeRead("during1"), MakeRead("during2"), MakeRead("during3")},
                           JobPriority::Normal, cancelDuringTheRead, Name("during"));
        cancelBeforeTheRead->store(true);
        held.Release();
        ASSERT_TRUE(completions.WaitFor(4));
    }

    EXPECT_EQ(completions.Done.size(), 4u);
    EXPECT_FALSE(readTheCancelledBatch.load());
    EXPECT_EQ(completions.Statuses("before"),
              (std::vector<FileReadStatus>{FileReadStatus::Cancelled, FileReadStatus::Cancelled}));
    EXPECT_EQ(completions.Statuses("during"), (std::vector<FileReadStatus>{FileReadStatus::Complete,
                                                                           FileReadStatus::Cancelled,
                                                                           FileReadStatus::Cancelled}));
}

TEST_F(FileReadQueueTest, AShutdownWithBatchesQueuedEndsEachOnceAndReadsNoMore)
{
    Completions completions;
    ReadGate held;
    {
        ::JobSystem::WorkStealingThreadPool pool(2);
        FileReadQueue queue(pool);
        queue.SetBeforeReadHookForTests(
            [&](const FileRead& read)
            {
                if (read.Path->filename().string().starts_with("held"))
                    held.Hold();
            });
        completions.Submit(queue, {MakeRead("held1")}, JobPriority::Normal, nullptr, Name("held1"));
        completions.Submit(queue, {MakeRead("held2")}, JobPriority::Normal, nullptr, Name("held2"));
        ASSERT_TRUE(held.WaitHeld(2));
        for (const char* name : {"queued1", "queued2", "queued3"})
            completions.Submit(queue, {MakeRead(name)}, JobPriority::Background, nullptr, Name(name));

        std::thread shutdown([&pool] { pool.Shutdown(); });
        const auto deadline = std::chrono::steady_clock::now() + kPatience;
        while (!pool.IsShuttingDown() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        held.Release();
        shutdown.join();
        ASSERT_TRUE(completions.WaitFor(5));
    }

    EXPECT_EQ(completions.Done.size(), 5u);
    EXPECT_EQ(completions.Statuses("held1"), std::vector<FileReadStatus>{FileReadStatus::Complete});
    EXPECT_EQ(completions.Statuses("held2"), std::vector<FileReadStatus>{FileReadStatus::Complete});
    for (const char* name : {"queued1", "queued2", "queued3"})
        EXPECT_EQ(completions.Statuses(name), std::vector<FileReadStatus>{FileReadStatus::Cancelled}) << name;
}

TEST_F(FileReadQueueTest, DestroyingTheQueueEndsItsQueuedBatchesOnceAsCancelled)
{
    Completions completions;
    ReadGate held;
    {
        ::JobSystem::WorkStealingThreadPool pool(2);
        auto queue = std::make_unique<FileReadQueue>(pool);
        queue->SetBeforeReadHookForTests(
            [&](const FileRead& read)
            {
                if (read.Path->filename().string().starts_with("held"))
                    held.Hold();
            });
        completions.Submit(*queue, {MakeRead("held1")}, JobPriority::Normal, nullptr, Name("held1"));
        completions.Submit(*queue, {MakeRead("held2")}, JobPriority::Normal, nullptr, Name("held2"));
        ASSERT_TRUE(held.WaitHeld(2));
        for (const char* name : {"queued1", "queued2", "queued3"})
            completions.Submit(*queue, {MakeRead(name)}, JobPriority::Background, nullptr, Name(name));

        queue.reset();
        held.Release();
        ASSERT_TRUE(completions.WaitFor(5));
    }

    EXPECT_EQ(completions.Done.size(), 5u);
    EXPECT_EQ(completions.Statuses("held1"), std::vector<FileReadStatus>{FileReadStatus::Complete});
    for (const char* name : {"queued1", "queued2", "queued3"})
        EXPECT_EQ(completions.Statuses(name), std::vector<FileReadStatus>{FileReadStatus::Cancelled}) << name;
}

TEST_F(FileReadQueueTest, AnInlineJobSystemReadsAndContinuesOnTheCaller)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);

    completions.Submit(queue, {MakeRead("inline")}, JobPriority::Normal, nullptr, Name("inline"));

    EXPECT_EQ(completions.Done.size(), 1u);
    EXPECT_EQ(completions.Statuses("inline"), std::vector<FileReadStatus>{FileReadStatus::Complete});
}

// The continuation is a job on a compute worker, never run on the read's blocking thread.
TEST_F(FileReadQueueTest, TheContinuationRunsAsAJobOnAComputeWorker)
{
    ::JobSystem::WorkStealingThreadPool pool(2);
    FileReadQueue queue(pool);
    const FileRead read = MakeRead("continued");
    FileReadResult result;
    std::promise<bool> onAComputeWorker;
    std::future<bool> continued = onAComputeWorker.get_future();
    queue.Submit({&read, 1}, {&result, 1}, JobPriority::Normal, nullptr,
                 [&] { onAComputeWorker.set_value(::JobSystem::WorkStealingThreadPool::IsComputeWorkerOf(&pool)); });
    ASSERT_EQ(continued.wait_for(kPatience), std::future_status::ready);
    EXPECT_TRUE(continued.get());
    EXPECT_EQ(result.Status, FileReadStatus::Complete);
}

// A range that no file can hold is refused before its bytes are allocated.
TEST_F(FileReadQueueTest, ARangeNoFileCanHoldIsRefused)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(1);
    FileReadQueue queue(pool);
    FileRead huge = MakeRead("huge");
    huge.Offset = 1;
    huge.Bytes = ~0ull - 1u;

    completions.Submit(queue, {huge}, JobPriority::Normal, nullptr, Name("huge"));

    ASSERT_TRUE(completions.WaitFor(1));
    const std::vector<FileReadResult>& results = completions.Done.find("huge")->second;
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results[0].Status, FileReadStatus::Failed);
    EXPECT_NE(results[0].Error.find("has no bytes"), std::string::npos) << results[0].Error;
    EXPECT_EQ(results[0].Bytes.Size(), 0u);
}

FileRead WholeFile(FileRead read, ReadRetry retry)
{
    read.Bytes = FileRead::kToEnd;
    read.Retry = retry;
    return read;
}

// The before-read hook runs before each try, so it counts the tries and writes the file at a chosen try.
TEST_F(FileReadQueueTest, ASaveWindowReadRetriesAnAbsentFile)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    const FileRead late = WholeFile(MakeRead("late"), ReadRetry::SaveWindow);
    const FileRead never = WholeFile(MakeRead("never"), ReadRetry::SaveWindow);
    const FileRead once = WholeFile(MakeRead("once"), ReadRetry::None);
    for (const FileRead& read : {late, never, once})
        std::filesystem::remove(*read.Path);
    std::map<std::string, int> tries;
    queue.SetBeforeReadHookForTests(
        [&tries](const FileRead& read)
        {
            const std::string name = read.Path->filename().string();
            if (++tries[name] == 3 && name == "late")
                std::ofstream(*read.Path, std::ios::binary) << "saved";
        });

    completions.Submit(queue, {late, never, once}, JobPriority::Normal, nullptr, Name("batch"));

    ASSERT_TRUE(completions.WaitFor(1));
    EXPECT_EQ(completions.Statuses("batch"),
              (std::vector<FileReadStatus>{FileReadStatus::Complete, FileReadStatus::Absent, FileReadStatus::Absent}));
    EXPECT_EQ(Text(completions.Done.find("batch")->second[0]), "saved");
    EXPECT_EQ(tries["late"], 3);
    EXPECT_EQ(tries["never"], 5);
    EXPECT_EQ(tries["once"], 1);
}

// A cancel raised during a try ends a SaveWindow read before its next try, so it frees its thread at once.
TEST_F(FileReadQueueTest, ACancelEndsASaveWindowReadBetweenItsTries)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    const FileRead absent = WholeFile(MakeRead("absent"), ReadRetry::SaveWindow);
    std::filesystem::remove(*absent.Path);
    const auto cancel = std::make_shared<std::atomic<bool>>(false);
    int tries = 0;
    queue.SetBeforeReadHookForTests(
        [&tries, cancel](const FileRead&)
        {
            ++tries;
            cancel->store(true, std::memory_order_release);
        });

    completions.Submit(queue, {absent}, JobPriority::Normal, cancel, Name("batch"));

    ASSERT_TRUE(completions.WaitFor(1));
    EXPECT_EQ(completions.Statuses("batch"), std::vector<FileReadStatus>{FileReadStatus::Cancelled});
    EXPECT_EQ(tries, 1);
}

TEST_F(FileReadQueueTest, AnEmptyFileIsTriedOnceMoreThenFails)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    const FileRead written = WholeFile(MakeRead("written", ""), ReadRetry::SaveWindow);
    const FileRead stays = WholeFile(MakeRead("stays", ""), ReadRetry::SaveWindow);
    const FileRead once = WholeFile(MakeRead("once", ""), ReadRetry::None);
    std::map<std::string, int> tries;
    queue.SetBeforeReadHookForTests(
        [&tries](const FileRead& read)
        {
            const std::string name = read.Path->filename().string();
            if (++tries[name] == 2 && name == "written")
                std::ofstream(*read.Path, std::ios::binary) << "saved";
        });

    completions.Submit(queue, {written, stays, once}, JobPriority::Normal, nullptr, Name("batch"));

    ASSERT_TRUE(completions.WaitFor(1));
    EXPECT_EQ(completions.Statuses("batch"),
              (std::vector<FileReadStatus>{FileReadStatus::Complete, FileReadStatus::Failed, FileReadStatus::Complete}));
    const std::vector<FileReadResult>& results = completions.Done.find("batch")->second;
    EXPECT_EQ(Text(results[0]), "saved");
    EXPECT_NE(results[1].Error.find("/stays is empty"), std::string::npos) << results[1].Error;
    EXPECT_EQ(results[2].Bytes.Size(), 0u);
    EXPECT_EQ(tries["written"], 2);
    EXPECT_EQ(tries["stays"], 2);
    EXPECT_EQ(tries["once"], 1);
}

// A path that holds a folder is there but cannot be read: Failed, not Absent.
TEST_F(FileReadQueueTest, AFolderAtThePathEndsFailedNotAbsent)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    const FileRead folder{&m_Paths.emplace_back(m_Root / "folder"), 0, FileRead::kToEnd, ReadRetry::None};
    std::filesystem::create_directories(*folder.Path);

    completions.Submit(queue, {folder}, JobPriority::Normal, nullptr, Name("folder"));

    ASSERT_TRUE(completions.WaitFor(1));
    EXPECT_EQ(completions.Statuses("folder"), std::vector<FileReadStatus>{FileReadStatus::Failed});
    const FileReadResult& result = completions.Done.find("folder")->second[0];
    EXPECT_NE(result.Error.find("could not be opened"), std::string::npos) << result.Error;
}

TEST_F(FileReadQueueTest, ACompleteReadCarriesTheFactsOfItsFile)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    const FileRead read = MakeRead("facts");

    completions.Submit(queue, {read}, JobPriority::Normal, nullptr, Name("facts"));

    ASSERT_TRUE(completions.WaitFor(1));
    const FileReadResult& result = completions.Done.find("facts")->second[0];
    ASSERT_EQ(result.Status, FileReadStatus::Complete);
    const std::optional<FileFacts> facts = ReadFileFacts(*read.Path);
    ASSERT_TRUE(facts.has_value());
    EXPECT_EQ(result.Facts, *facts);
    EXPECT_EQ(result.Facts.Size, 10);
}

// The facts are taken after the last byte, so the asset size check sees a file that grew during the read.
TEST_F(FileReadQueueTest, AFileThatGrowsDuringTheReadCarriesItsLargerSize)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    const FileRead read = WholeFile(MakeRead("grows"), ReadRetry::None);
    queue.SetAfterOpenHookForTests([](const FileRead& opened)
                                   { std::ofstream(*opened.Path, std::ios::binary | std::ios::app) << "more"; });

    completions.Submit(queue, {read}, JobPriority::Normal, nullptr, Name("grows"));

    ASSERT_TRUE(completions.WaitFor(1));
    const FileReadResult& result = completions.Done.find("grows")->second[0];
    ASSERT_EQ(result.Status, FileReadStatus::Complete);
    EXPECT_EQ(Text(result), "0123456789");
    EXPECT_EQ(result.Facts.Size, 14);
}

// The facts the registry records are what the standard library reads for a file, and there are none for a
// folder or a missing path; a link gives the facts of its file.
TEST_F(FileReadQueueTest, TheFactsOfAPathAreWhatTheStandardLibraryReads)
{
    const std::filesystem::path file = *MakeRead("file").Path;
    const std::filesystem::path folder = m_Root / "folder";
    std::filesystem::create_directories(folder);

    const std::optional<FileFacts> facts = ReadFileFacts(file);
    ASSERT_TRUE(facts.has_value());
    EXPECT_EQ(facts->Size, static_cast<int64_t>(std::filesystem::file_size(file)));
    EXPECT_EQ(facts->WriteTime,
              static_cast<int64_t>(std::filesystem::last_write_time(file).time_since_epoch().count()));
    EXPECT_EQ(facts->Id, GameEngine::ReadFileIdentity(file).ToString());
    EXPECT_FALSE(facts->Id.empty());
    EXPECT_FALSE(ReadFileFacts(folder).has_value());
    EXPECT_FALSE(ReadFileFacts(m_Root / "missing").has_value());

    const std::filesystem::path link = m_Root / "link";
    std::error_code error;
    std::filesystem::create_symlink(file, link, error);
    if (error)
        GTEST_SKIP() << "this account cannot create a symbolic link: " << error.message();
    EXPECT_EQ(ReadFileFacts(link), facts);
}

#ifndef _WIN32
using GameEngine::Testing::OpenDescriptorCount;
#endif

// Reads that complete, retry an empty file and fail after the open leave no handle. Off Windows the count of
// open descriptors is the check. A rename over each file must also succeed: on Windows a MoveFileEx replace
// refuses a target that any handle holds, whatever its sharing, so a left handle fails it.
TEST_F(FileReadQueueTest, AFinishedReadLeavesNoHandleOnTheFile)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    const FileRead whole = WholeFile(MakeRead("whole"), ReadRetry::SaveWindow);
    const FileRead empty = WholeFile(MakeRead("empty", ""), ReadRetry::SaveWindow);
    FileRead pastTheEnd = MakeRead("past");
    pastTheEnd.Offset = 11;
#ifndef _WIN32
    const int before = OpenDescriptorCount();
#endif

    completions.Submit(queue, {whole, empty, pastTheEnd}, JobPriority::Normal, nullptr, Name("batch"));

    ASSERT_TRUE(completions.WaitFor(1));
    EXPECT_EQ(completions.Statuses("batch"),
              (std::vector<FileReadStatus>{FileReadStatus::Complete, FileReadStatus::Failed, FileReadStatus::Failed}));
#ifndef _WIN32
    EXPECT_EQ(OpenDescriptorCount(), before);
#endif
    for (const FileRead& read : {whole, empty, pastTheEnd})
    {
        std::filesystem::path replacement = *read.Path;
        replacement += ".new";
        std::ofstream(replacement, std::ios::binary) << "new";
        std::error_code error;
        std::filesystem::rename(replacement, *read.Path, error);
        EXPECT_FALSE(error) << read.Path->filename() << ": " << error.message();
    }
}

FileRead Digest(FileRead read)
{
    read.Want = ReadWant::Fnv1a64;
    return read;
}

// 200 KiB of varied bytes: more than the digest's fold buffer.
std::string LargeContent()
{
    std::string bytes(200 * 1024, '\0');
    for (std::size_t index = 0; index < bytes.size(); ++index)
        bytes[index] = static_cast<char>((index * 31 + index / 7) & 0xFF);
    return bytes;
}

// Reads `read` through a queue on an inline job system: the read and its continuation run on the calling thread
// before Submit returns, so an allocation fault that the caller armed sees the read's allocations.
FileReadResult ReadInline(FileReadQueue& queue, const FileRead& read)
{
    FileReadResult result;
    bool continued = false;
    queue.Submit({&read, 1}, {&result, 1}, JobPriority::Normal, nullptr, [&continued] { continued = true; });
    EXPECT_TRUE(continued) << "the read did not end on the calling thread";
    return result;
}

TEST_F(FileReadQueueTest, ADigestIsTheFnv1a64OfItsRangeAndKeepsNoBytes)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    const std::string large = LargeContent();
    const FileRead whole = Digest(WholeFile(MakeRead("large", large), ReadRetry::None));
    FileRead range = Digest(MakeRead("range"));
    range.Offset = 2;
    range.Bytes = 5;

    completions.Submit(queue, {whole, range}, JobPriority::Normal, nullptr, Name("digests"));

    ASSERT_TRUE(completions.WaitFor(1));
    const std::vector<FileReadResult>& results = completions.Done.find("digests")->second;
    ASSERT_EQ(completions.Statuses("digests"),
              (std::vector<FileReadStatus>{FileReadStatus::Complete, FileReadStatus::Complete}));
    EXPECT_EQ(results[0].Digest, GameEngine::Hashing::Fnv1a64(large.data(), large.size()));
    EXPECT_EQ(results[1].Digest, GameEngine::Hashing::Fnv1a64("23456", 5));
    EXPECT_EQ(results[0].Bytes.Size(), 0u);
    EXPECT_EQ(results[0].Facts.Size, static_cast<int64_t>(large.size()));
}

// The digest folds through a fixed buffer: a buffer of the file's size is never allocated.
TEST_F(FileReadQueueTest, ADigestAllocatesNoBufferOfTheFileSize)
{
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    const std::string large = LargeContent();
    const FileRead read = Digest(WholeFile(MakeRead("large", large), ReadRetry::None));

    FileReadResult result;
    bool fired = false;
    {
        GameEngine::Memory::Testing::ScopedAllocationFault fault{large.size(), 1,
                                                                 GameEngine::Memory::Testing::FaultRepeat::Every};
        result = ReadInline(queue, read);
        fired = fault.Fired();
    }

    ASSERT_EQ(result.Status, FileReadStatus::Complete) << result.Error;
    EXPECT_EQ(result.Digest, GameEngine::Hashing::Fnv1a64(large.data(), large.size()));
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_FALSE(fired);
}

// A digest of a large file asks for one fold buffer of 64 KiB on the heap; a byte read of a large file asks for none.
TEST_F(FileReadQueueTest, OnlyADigestAllocatesTheFoldBuffer)
{
    if (!GameEngine::Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << GameEngine::Memory::Testing::kEngineAllocationsNotCounted;
    using GameEngine::Memory::Testing::FaultRepeat;
    using GameEngine::Memory::Testing::ScopedAllocationFault;
    constexpr std::size_t kFoldBytes = 64 * 1024;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    const std::string large = LargeContent();
    const FileRead digest = Digest(WholeFile(MakeRead("large", large), ReadRetry::None));
    const FileRead bytes = WholeFile(MakeRead("large bytes", large), ReadRetry::None);

    uint32_t foldBuffersOfADigest = 0;
    {
        ScopedAllocationFault fault{kFoldBytes, 1, FaultRepeat::Every};
        EXPECT_EQ(ReadInline(queue, digest).Status, FileReadStatus::Failed);
        foldBuffersOfADigest = fault.DeniedCount();
    }
    bool aByteReadAsked = false;
    {
        const ScopedAllocationFault fault{kFoldBytes, 1, FaultRepeat::Every};
        EXPECT_EQ(ReadInline(queue, bytes).Status, FileReadStatus::Complete);
        aByteReadAsked = fault.Fired();
    }

    EXPECT_EQ(foldBuffersOfADigest, 1u);
    EXPECT_FALSE(aByteReadAsked);
}

// A digest of a file that is written in place after the open, with its size kept and its write time moved, fails:
// it never ends Complete with the new facts and a hash that need not be of the new bytes. A byte read keeps its bytes.
TEST_F(FileReadQueueTest, ADigestOfAFileWrittenDuringTheReadFails)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    const FileRead digest = Digest(WholeFile(MakeRead("rewritten"), ReadRetry::None));
    const FileRead bytes = WholeFile(MakeRead("rewritten_bytes"), ReadRetry::None);
    queue.SetAfterOpenHookForTests(
        [](const FileRead& opened)
        {
            std::fstream(*opened.Path, std::ios::binary | std::ios::in | std::ios::out) << "ABCDEFGHIJ";
            std::filesystem::last_write_time(*opened.Path,
                                             std::filesystem::last_write_time(*opened.Path) + std::chrono::seconds(2));
        });

    completions.Submit(queue, {digest, bytes}, JobPriority::Normal, nullptr, Name("rewritten"));

    ASSERT_TRUE(completions.WaitFor(1));
    const std::vector<FileReadResult>& results = completions.Done.find("rewritten")->second;
    EXPECT_EQ(results[0].Status, FileReadStatus::Failed);
    EXPECT_FALSE(results[0].Digest.has_value());
    EXPECT_NE(results[0].Error.find("changed during its digest"), std::string::npos) << results[0].Error;
    ASSERT_EQ(results[1].Status, FileReadStatus::Complete) << results[1].Error;
    EXPECT_EQ(Text(results[1]), "ABCDEFGHIJ");
}

// Equal facts end the read before the open, for either want and also inside a save window.
TEST_F(FileReadQueueTest, AReadWithEqualFactsEndsUnchangedAndOpensNoFile)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    FileRead digest = Digest(WholeFile(MakeRead("digest"), ReadRetry::SaveWindow));
    FileRead bytes = WholeFile(MakeRead("bytes"), ReadRetry::None);
    const std::optional<FileFacts> facts = ReadFileFacts(*digest.Path);
    ASSERT_TRUE(facts.has_value());
    digest.SkipIfFactsEqual = facts;
    bytes.SkipIfFactsEqual = ReadFileFacts(*bytes.Path);
    int tries = 0;
    int opens = 0;
    queue.SetBeforeReadHookForTests([&tries](const FileRead&) { ++tries; });
    queue.SetAfterOpenHookForTests([&opens](const FileRead&) { ++opens; });

    completions.Submit(queue, {digest, bytes}, JobPriority::Normal, nullptr, Name("batch"));

    ASSERT_TRUE(completions.WaitFor(1));
    EXPECT_EQ(completions.Statuses("batch"),
              (std::vector<FileReadStatus>{FileReadStatus::Unchanged, FileReadStatus::Unchanged}));
    const FileReadResult& result = completions.Done.find("batch")->second[0];
    EXPECT_EQ(result.Facts, *facts);
    EXPECT_FALSE(result.Digest.has_value());
    EXPECT_EQ(tries, 2);
    EXPECT_EQ(opens, 0);
}

TEST_F(FileReadQueueTest, AReadWithOtherFactsReadsTheFile)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    FileRead read = Digest(WholeFile(MakeRead("edited"), ReadRetry::None));
    std::optional<FileFacts> facts = ReadFileFacts(*read.Path);
    ASSERT_TRUE(facts.has_value());
    facts->Size += 1;
    read.SkipIfFactsEqual = facts;

    completions.Submit(queue, {read}, JobPriority::Normal, nullptr, Name("edited"));

    ASSERT_TRUE(completions.WaitFor(1));
    const FileReadResult& result = completions.Done.find("edited")->second[0];
    ASSERT_EQ(result.Status, FileReadStatus::Complete) << result.Error;
    EXPECT_EQ(result.Digest, GameEngine::Hashing::Fnv1a64("0123456789", 10));
}

// A digest keeps no bytes, so the save window's empty-file rule counts the bytes it folded.
TEST_F(FileReadQueueTest, ASaveWindowDigestEndsAtItsFirstCompleteTryAndRefusesAnEmptyFile)
{
    Completions completions;
    ::JobSystem::WorkStealingThreadPool pool(0);
    FileReadQueue queue(pool);
    const FileRead full = Digest(WholeFile(MakeRead("full"), ReadRetry::SaveWindow));
    const FileRead empty = Digest(WholeFile(MakeRead("empty", ""), ReadRetry::SaveWindow));
    std::map<std::string, int> tries;
    queue.SetBeforeReadHookForTests([&tries](const FileRead& read) { ++tries[read.Path->filename().string()]; });

    completions.Submit(queue, {full, empty}, JobPriority::Normal, nullptr, Name("batch"));

    ASSERT_TRUE(completions.WaitFor(1));
    EXPECT_EQ(completions.Statuses("batch"),
              (std::vector<FileReadStatus>{FileReadStatus::Complete, FileReadStatus::Failed}));
    EXPECT_NE(completions.Done.find("batch")->second[1].Error.find("/empty is empty"), std::string::npos);
    EXPECT_EQ(tries["full"], 1);
    EXPECT_EQ(tries["empty"], 2);
}

} // namespace
