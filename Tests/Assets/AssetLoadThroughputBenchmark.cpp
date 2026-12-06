// Opt-in benchmark (DISABLED_): loads the data set under GE_BENCH_ROOT through AssetIOService::SubmitRead, each load a
// chain on the FileReadQueue at its cap of reads at once, and prints one "[load-throughput] <JSON>" line per pass.
// Run Prepare<Shape>, then Measure<Shape> in a new process. Quote only a Release number.
#include "Assets/AssetDecodeGate.h"
#include "Assets/AssetIOService.h"
#include "Core/EngineLoggerBridge.h"
#include "FileSystem/FileReadQueue.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Types/ByteBuffer.h"
#include "Types/Fnv1a.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <utility>

#include <gtest/gtest.h>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{

struct DataSetShape
{
    const char* Name;
    size_t FileCount;
    size_t FileBytes;
};

// Many small files, the shape of the July measurement of small-file reads.
constexpr DataSetShape kSmallShape{"small", 2000, size_t{32} << 10};
// A few files of the size of a 4096 x 4096 RGBA8 texture or a large model.
constexpr DataSetShape kLargeShape{"large", 8, size_t{64} << 20};
static_assert(kSmallShape.FileBytes % sizeof(uint64) == 0 && kLargeShape.FileBytes % sizeof(uint64) == 0);

// After a restart, pass 1 reads the file data from the disk; the size check before the timer has
// read the file metadata. Every later read comes from the file cache.
constexpr size_t kPasses = 5;
constexpr uint64 kContentSeed = 0x7EAD7E57ull;
constexpr auto kPassTimeout = std::chrono::minutes(10);
constexpr double kBytesPerMegabyte = 1.0e6;
using Milliseconds = std::chrono::duration<double, std::milli>;
using Seconds = std::chrono::duration<double>;
constexpr const char* kRootVariable = "GE_BENCH_ROOT";

#if defined(NDEBUG)
constexpr bool kAssertsOn = false;
#else
constexpr bool kAssertsOn = true;
#endif

struct PassResult
{
    // The decode gate's slots, from AssetIOService::GetDecodeGate; 0 when the service has no gate.
    size_t GateSlots = 0;
    size_t Pass = 0;
    size_t Files = 0;
    uint64 Bytes = 0;
    size_t Failed = 0;
    std::chrono::steady_clock::duration Wall{};
    bool TimedOut = false;
};

// Shared by the read callbacks of one pass: the last read to finish fulfills Done.
struct PassProgress
{
    std::atomic<size_t> Remaining{0};
    std::atomic<size_t> Failed{0};
    std::atomic<uint64> Bytes{0};
    std::promise<void> Done;
};

// Empty when GE_BENCH_ROOT is not set.
fs::path DataSetDirectory(const DataSetShape& shape)
{
    const char* root = std::getenv(kRootVariable);
    if (root == nullptr || root[0] == '\0')
        return {};
    return fs::path(root) / "asset-read-throughput" / shape.Name;
}

String RootUnsetMessage()
{
    return String(kRootVariable) + " is not set: set it to a directory on the disk to measure";
}

fs::path DataSetFile(const fs::path& directory, size_t index)
{
    return directory / std::format("file_{:05}.bin", index);
}

// Seeded per file, so no two files and no two blocks of a file hold the same bytes.
void FillFileContent(ByteBuffer& buffer, size_t fileIndex)
{
    const uint64 fileState = Hashing::HashCombine(kContentSeed, fileIndex);
    const size_t words = buffer.Size() / sizeof(uint64);
    for (size_t word = 0; word < words; ++word)
    {
        const uint64 value = Hashing::SplitMix64(fileState + word);
        std::memcpy(buffer.Data() + word * sizeof(uint64), &value, sizeof(uint64));
    }
}

bool WriteDataSet(const fs::path& directory, const DataSetShape& shape)
{
    std::error_code error;
    fs::remove_all(directory, error);
    fs::create_directories(directory, error);
    if (error)
        return false;
    ByteBuffer buffer(shape.FileBytes);
    for (size_t index = 0; index < shape.FileCount; ++index)
    {
        FillFileContent(buffer, index);
        std::ofstream file(DataSetFile(directory, index), std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(buffer.Data()), static_cast<std::streamsize>(buffer.Size()));
        file.close();
        if (file.fail())
            return false;
    }
    return true;
}

// The metadata of every file of the data set; empty, with `outError` set, when a file is missing or has another size.
Vector<AssetMetadata> ListDataSet(const fs::path& directory, const DataSetShape& shape, String& outError)
{
    Vector<AssetMetadata> files;
    files.reserve(shape.FileCount);
    for (size_t index = 0; index < shape.FileCount; ++index)
    {
        const fs::path path = DataSetFile(directory, index);
        std::error_code error;
        const auto bytes = fs::file_size(path, error);
        if (error || bytes != shape.FileBytes)
        {
            outError = path.string() + " is missing or is not " + std::to_string(shape.FileBytes) +
                       " bytes: run the Prepare test of the " + shape.Name + " shape first";
            return {};
        }
        AssetMetadata metadata;
        metadata.Guid = GUID::Generate();
        metadata.Type = AssetType::Unknown;
        metadata.Path = path;
        metadata.Name = path.stem().string();
        metadata.Extension = path.extension().string();
        metadata.FileSize = shape.FileBytes;
        files.push_back(std::move(metadata));
    }
    return files;
}

void FinishRead(PassProgress& progress)
{
    if (progress.Remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
        progress.Done.set_value();
}

void RecordRead(PassProgress& progress, const ByteBuffer& bytes, size_t expectedBytes)
{
    if (bytes.Size() == expectedBytes)
        progress.Bytes.fetch_add(bytes.Size(), std::memory_order_relaxed);
    else
        progress.Failed.fetch_add(1, std::memory_order_relaxed);
    FinishRead(progress);
}

void RecordFailure(PassProgress& progress)
{
    progress.Failed.fetch_add(1, std::memory_order_relaxed);
    FinishRead(progress);
}

// One pass: a service started as AssetManager starts it loads every file, each load a chain whose one step reads
// the payload on the pass's FileReadQueue. The time runs from the first SubmitRead to the last decode continuation
// or failure; the start and the stop of the service are not timed. The row keeps the gate size of the service.
PassResult MeasurePass(JobSystem::WorkStealingThreadPool& pool, const Vector<AssetMetadata>& files)
{
    FileSystem::FileReadQueue reads(pool);
    AssetIOService service;
    service.Start(reads);
    PassResult result;
    const std::shared_ptr<AssetDecodeGate> gate = service.GetDecodeGate();
    result.GateSlots = gate != nullptr ? gate->MaxWorkers() : 0;

    auto progress = std::make_shared<PassProgress>();
    progress->Remaining.store(files.size(), std::memory_order_relaxed);
    std::future<void> done = progress->Done.get_future();

    const auto start = std::chrono::steady_clock::now();
    for (const AssetMetadata& metadata : files)
    {
        AssetIOService::ReadRequest request;
        request.AssetGuid = metadata.Guid;
        request.Metadata = metadata;
        request.ProcessData = [progress, expectedBytes = metadata.FileSize](ByteBuffer bytes) -> SharedPtr<Asset>
        {
            RecordRead(*progress, bytes, expectedBytes);
            return nullptr;
        };
        request.OnFailure = [progress](const String&) { RecordFailure(*progress); };
        service.SubmitRead(std::move(request));
    }
    const bool finished = done.wait_for(kPassTimeout) == std::future_status::ready;
    const std::chrono::steady_clock::duration wall = std::chrono::steady_clock::now() - start;
    service.Stop();

    result.Files = files.size();
    result.Bytes = progress->Bytes.load();
    result.Failed = progress->Failed.load();
    result.Wall = wall;
    result.TimedOut = !finished;
    return result;
}

// A row is void when a read failed, the pass timed out or the bytes read are not every byte of the data set.
bool IsVoid(const DataSetShape& shape, const PassResult& result)
{
    return result.Failed > 0 || result.TimedOut || result.Bytes != result.Files * shape.FileBytes;
}

double FilesPerSecond(const PassResult& result)
{
    return static_cast<double>(result.Files - result.Failed) / Seconds(result.Wall).count();
}

double MegabytesPerSecond(const PassResult& result)
{
    return static_cast<double>(result.Bytes) / kBytesPerMegabyte / Seconds(result.Wall).count();
}

void PrintResultLine(const DataSetShape& shape, const PassResult& result, size_t poolWorkers)
{
    Logger::Log::Info("[load-throughput] {{\"shape\":\"{}\",\"file_bytes\":{},\"gate_slots\":{},\"pass\":{},"
                      "\"files\":{},\"bytes\":{},\"failed\":{},\"timed_out\":{},\"wall_ms\":{:.3f},"
                      "\"files_per_s\":{:.1f},\"mb_per_s\":{:.1f},\"pool_workers\":{},\"asserts\":{},\"void\":{}}}",
                      shape.Name, shape.FileBytes, result.GateSlots, result.Pass, result.Files, result.Bytes,
                      result.Failed, result.TimedOut ? "true" : "false", Milliseconds(result.Wall).count(),
                      FilesPerSecond(result), MegabytesPerSecond(result), poolWorkers, kAssertsOn ? "true" : "false",
                      IsVoid(shape, result) ? "true" : "false");
}

void PrintTable(const DataSetShape& shape, const Vector<PassResult>& results)
{
    Logger::Log::Info("{:<6} {:>4} {:>12} {:>10} {:>10} {:>6}", "shape", "pass", "files/s", "MB/s", "wall ms",
                      "failed");
    for (const PassResult& result : results)
    {
        Logger::Log::Info("{:<6} {:>4} {:>12.1f} {:>10.1f} {:>10.3f} {:>6}{}", shape.Name, result.Pass,
                          FilesPerSecond(result), MegabytesPerSecond(result),
                          Milliseconds(result.Wall).count(), result.Failed, IsVoid(shape, result) ? "  VOID" : "");
    }
}

// Routes this executable's log to the engine's log state at Info, which prints to the console. A process that runs
// one benchmark test has no other log setup, and the result lines are log lines.
void RouteLogToConsole()
{
    Logger::Log::RedirectToSharedState(GetEngineLoggerState());
    Logger::Log::Initialize({});
}

void PrepareDataSet(const DataSetShape& shape)
{
    RouteLogToConsole();
    const fs::path directory = DataSetDirectory(shape);
    ASSERT_FALSE(directory.empty()) << RootUnsetMessage();
    ASSERT_TRUE(WriteDataSet(directory, shape)) << "Cannot write the data set to " << directory.string();
    Logger::Log::Info("[load-throughput] prepared {} files of {} bytes in {}; restart the machine before Measure for "
                      "a read from the disk",
                      shape.FileCount, shape.FileBytes, directory.string());
    Logger::Log::Flush();
}

// Every pass loads the whole data set with a new service and read queue. A void row fails.
void MeasureDataSet(const DataSetShape& shape)
{
    RouteLogToConsole();
    const fs::path directory = DataSetDirectory(shape);
    ASSERT_FALSE(directory.empty()) << RootUnsetMessage();
    String listError;
    const Vector<AssetMetadata> files = ListDataSet(directory, shape, listError);
    ASSERT_EQ(files.size(), shape.FileCount) << listError;

    JobSystem::WorkStealingThreadPool pool;
    Vector<PassResult> results;
    for (size_t pass = 1; pass <= kPasses; ++pass)
    {
        PassResult result = MeasurePass(pool, files);
        result.Pass = pass;
        PrintResultLine(shape, result, pool.GetWorkerCount());
        results.push_back(result);
    }
    pool.Shutdown();

    PrintTable(shape, results);
    Logger::Log::Flush();
    for (const PassResult& result : results)
    {
        EXPECT_FALSE(IsVoid(shape, result))
            << shape.Name << " pass " << result.Pass << ": " << result.Failed << " failed read(s), " << result.Bytes
            << " of " << result.Files * shape.FileBytes << " bytes" << (result.TimedOut ? ", timed out" : "");
    }
}

} // namespace

TEST(AssetLoadThroughputBenchmark, DISABLED_PrepareSmall)
{
    PrepareDataSet(kSmallShape);
}

TEST(AssetLoadThroughputBenchmark, DISABLED_PrepareLarge)
{
    PrepareDataSet(kLargeShape);
}

TEST(AssetLoadThroughputBenchmark, DISABLED_MeasureSmall)
{
    MeasureDataSet(kSmallShape);
}

TEST(AssetLoadThroughputBenchmark, DISABLED_MeasureLarge)
{
    MeasureDataSet(kLargeShape);
}
