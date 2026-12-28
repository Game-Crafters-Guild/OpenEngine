#include "Assets/AssetIOService.h"

#include "FileSystem/FileReadQueue.h"
#include "FileSystem/NoFileIoScope.h"
#include "Assets/AssetDecodeInputFiles.h"
#include "Assets/AssetTasks.h"
#include "Assets/AssetDecodeGate.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <utility>

namespace GameEngine
{

namespace
{
constexpr const char* kStoppedError = "Asset read abandoned: AssetIOService stopped";
constexpr const char* kCancelledError = "Asset load cancelled";
constexpr const char* kNotQueuedError = "Asset load abandoned: its first step could not be put on the job system";

// The chain steps that run on this thread now. Stop() must not run inside one: it waits for them.
thread_local int t_ChainStepDepth = 0;

struct ChainStepScope
{
    ChainStepScope() { ++t_ChainStepDepth; }
    ~ChainStepScope() { --t_ChainStepDepth; }
    ChainStepScope(const ChainStepScope&) = delete;
    ChainStepScope& operator=(const ChainStepScope&) = delete;
};

// A NextLoadStep runs on this thread now. RunLoadOnThisThread must not run inside one: it waits for the step.
thread_local bool t_InNextLoadStep = false;

struct NextLoadStepScope
{
    NextLoadStepScope() { t_InNextLoadStep = true; }
    ~NextLoadStepScope() { t_InNextLoadStep = false; }
    NextLoadStepScope(const NextLoadStepScope&) = delete;
    NextLoadStepScope& operator=(const NextLoadStepScope&) = delete;
};

bool IsCancelled(const AssetIOService::ReadRequest& request)
{
    return request.CancelRequested && request.CancelRequested->load(std::memory_order_acquire);
}

AssetLoadPriority PriorityNow(const std::shared_ptr<const std::atomic<AssetLoadPriority>>& priority)
{
    return priority ? priority->load(std::memory_order_acquire) : AssetLoadPriority::Normal;
}

// An Awaited load is the one a ready gate or a thread waits for: its steps and its decode run Awaited, the others
// Background so that a scan flood stays off the frame's Normal lane. A read and the step after it run at the read's
// level: Awaited for an Awaited load, Normal for a High load.
JobSystem::JobPriority StepJobPriority(AssetLoadPriority priority)
{
    return priority == AssetLoadPriority::Awaited ? JobSystem::JobPriority::Awaited
                                                  : JobSystem::JobPriority::Background;
}

JobSystem::JobPriority ReadJobPriority(AssetLoadPriority priority)
{
    switch (priority)
    {
    case AssetLoadPriority::Awaited:
        return JobSystem::JobPriority::Awaited;
    case AssetLoadPriority::High:
        return JobSystem::JobPriority::Normal;
    default:
        return JobSystem::JobPriority::Background;
    }
}

// A texture decode that misses the cook cache runs the import cook (CookTexture)
// inside its decode job, minutes for a large texture; the decode gate keeps
// these, with their cooks' helper bands, to its texture share.
AssetDecodeGate::Work DecodeWork(const AssetIOService::ReadRequest& request)
{
    return request.Metadata.Type == AssetType::Texture ? AssetDecodeGate::Work::Texture
                                                       : AssetDecodeGate::Work::Other;
}
} // namespace

// The gate slot of a claimed request. Its destruction releases the slot, so a decode that runs, is cancelled
// or is refused at submit gives it back exactly once. Never destroyed under Admission::Mutex: a release admits
// the next requests under it. Not in the anonymous namespace: AssetIOService::AssetLoadChain holds one.
struct SlotToken
{
    std::shared_ptr<AssetDecodeGate> Gate;
    AssetDecodeGate::Work Work;

    SlotToken(std::shared_ptr<AssetDecodeGate> gate, AssetDecodeGate::Work work) : Gate(std::move(gate)), Work(work) {}
    SlotToken(SlotToken&& other) noexcept : Gate(std::move(other.Gate)), Work(other.Work) { other.Gate.reset(); }
    SlotToken& operator=(SlotToken&&) = delete;
    SlotToken(const SlotToken&) = delete;
    SlotToken& operator=(const SlotToken&) = delete;
    ~SlotToken()
    {
        if (Gate)
            Gate->Release(Work);
    }
};

namespace
{

// Callback invocations are fenced: a throwing completion callback must not
// escape into a chain step or the job system.
void InvokeOnFailure(const AssetIOService::ReadRequest& request, const String& error)
{
    if (!request.OnFailure)
        return;
    try
    {
        request.OnFailure(error);
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("AssetIOService: OnFailure callback threw for {}: {}",
                           request.AssetGuid.ToString(), e.what());
    }
    catch (...)
    {
        Logger::Log::Error("AssetIOService: OnFailure callback threw for {}", request.AssetGuid.ToString());
    }
}

void InvokeOnDecoded(const AssetIOService::ReadRequest& request, const SharedPtr<Asset>& asset)
{
    if (!request.OnDecoded)
        return;
    try
    {
        request.OnDecoded(asset);
    }
    catch (const std::exception& e)
    {
        Logger::Log::Error("AssetIOService: OnDecoded callback threw for {}: {}",
                           request.AssetGuid.ToString(), e.what());
    }
    catch (...)
    {
        Logger::Log::Error("AssetIOService: OnDecoded callback threw for {}", request.AssetGuid.ToString());
    }
}

// The bytes of a read of `metadata`'s file, or why the read is refused. AssetMetadata::FileSize can lag
// behind a rebuilt asset: the read is accepted when the file's size after the last byte equals the bytes,
// or when the asset is a text type.
bool AcceptRead(const AssetMetadata& metadata, FileSystem::FileReadResult& result, ByteBuffer& outData,
                String& outError)
{
    outData = ByteBuffer();
    outError.clear();
    if (result.Status != FileSystem::FileReadStatus::Complete)
    {
        outError = "Failed to read file: " + result.Error;
        return false;
    }
    if (result.Bytes.Size() != metadata.FileSize)
    {
        const bool sizeConfirmed = static_cast<uint64>(result.Facts.Size) == result.Bytes.Size();
        if (!sizeConfirmed && !IsTextBasedAssetType(metadata.Type))
        {
            outError = "File size mismatch for " + PathToUtf8(metadata.Path) + ": expected " +
                       std::to_string(metadata.FileSize) + ", got " + std::to_string(result.Bytes.Size());
            return false;
        }
        Logger::Log::Debug("AssetIOService: accepting stale fileSize for {} (expected {}, got {})",
                           PathToUtf8(metadata.Path), metadata.FileSize, result.Bytes.Size());
    }
    outData = std::move(result.Bytes);
    return true;
}

void ReportRead(const AssetIOService::ReadRequest& request, std::chrono::microseconds duration, size_t bytes,
                const String* error)
{
    AssetTaskPerformanceMonitor::GetInstance().RecordTaskExecution("AssetFileIOTask", duration.count() / 1000.0,
                                                                   error == nullptr);
    if (error)
    {
        Logger::Log::Error("AssetIOService: read failed for {} ({}) after {}μs: {}",
                           PathToUtf8(request.Metadata.Path), request.AssetGuid.ToString(), duration.count(), *error);
        return;
    }
    // The level check comes first, so a read below Debug level builds no GUID string.
    if (Logger::Log::ShouldLog(Logger::LogLevel::Debug))
    {
        Logger::Log::Debug("AssetIOService: read {} bytes for {} in {}μs", bytes, request.AssetGuid.ToString(),
                           duration.count());
    }
}

// The load's next step, under the no-file mark. The mark covers only the step: on an inline pool the batch's
// reads, their continuation and the decode run nested on this thread, and a decode may read the disk.
AssetLoadStep NextStepOf(AssetIOService::ReadRequest& request, AssetLoadState& state)
{
    const FileSystem::NoFileIoScope noFileIo;
    const NextLoadStepScope inStep;
    return request.NextLoadStep ? request.NextLoadStep(state) : ReadTheAssetThenDecode(state);
}
} // namespace

// One claimed request; its jobs run one at a time. Stage is Waiting while a job of it
// is queued, Running while one runs, Failing while its last step calls OnFailure, and Ended once it ended or
// another thread took it back. The reads use the chain's paths and result slots, not the request's: another
// thread can move the request out while a read runs.
struct AssetIOService::AssetLoadChain
{
    enum class Stage : uint8
    {
        Waiting,
        Running,
        Failing,
        Ended
    };

    // Where the chain's jobs run: on the pool and the read queue, or on the thread that called RunLoadOnThisThread.
    enum class RunsOn : uint8
    {
        Pool,
        Caller
    };

    AssetLoadChain(ReadRequest request, RunsOn thread)
        : Request(std::move(request))
        , Thread(thread)
        , CancelRequested(Request.CancelRequested)
        , Path(Request.Metadata.Path)
        , Priority(Request.Priority)
    {
    }

    // The levels of the next job and of the next read: the load can be raised while the chain runs.
    JobSystem::JobPriority StepPriority() const { return StepJobPriority(PriorityNow(Priority)); }
    JobSystem::JobPriority ReadPriority() const { return ReadJobPriority(PriorityNow(Priority)); }

    ReadRequest Request;
    const RunsOn Thread;
    std::optional<SlotToken> Slot; // empty in inline mode and on a caller
    // A copy that the searches for a load read under Admission::Mutex while a step uses the request.
    const std::shared_ptr<std::atomic<bool>> CancelRequested;
    const std::filesystem::path Path;
    const std::shared_ptr<const std::atomic<AssetLoadPriority>> Priority;
    // Raised by the thread that takes the chain back and by CancelRequest: a read not yet ended ends Cancelled.
    const std::shared_ptr<std::atomic<bool>> StopRead = std::make_shared<std::atomic<bool>>(false);
    std::atomic<Stage> CurrentStage{Stage::Waiting};
    // The job the chain waits for is its decode: no read writes into the chain. Under Admission::Mutex.
    bool DecodeQueued = false;

    // The batch in flight: written by the step that submits it, read by the step of its continuation. Stop does
    // not touch it, so a read that ends after Stop took the chain back writes into the chain, not freed memory.
    size_t BatchesSubmitted = 0;
    bool BatchReadsAsset = false; // Batch[0] reads Path
    Vector<AssetLoadFile> BatchFiles; // the paths the reads of the batch point at
    Vector<FileSystem::FileRead> Batch;
    Vector<FileSystem::FileReadResult> BatchResults;
    std::chrono::steady_clock::time_point ReadStart;
    // What the batches read; only the chain's steps and its decode use it.
    AssetLoadState State;
};

AssetIOService::~AssetIOService()
{
    Stop();
}

void AssetIOService::Start(FileSystem::FileReadQueue& reads)
{
    JobSystem::WorkStealingThreadPool& jobSystem = reads.Pool();
    Admission& admission = *m_Admission;
    {
        std::lock_guard<std::mutex> lock(admission.Mutex);
        if (admission.Running)
        {
            Logger::Log::Warning("AssetIOService: Start called while already running");
            return;
        }
        admission.Pool = &jobSystem;
        admission.Reads = &reads;
        admission.Running = true;
        admission.InlineMode = jobSystem.IsInlineMode();

        // Inline pool (0 workers, e.g. single-threaded wasm): SubmitRead runs the chain's steps, its reads
        // and its decode on the calling thread. The decode gate stays unarmed: with no workers to protect
        // it only adds a slot a nested load could self-deadlock on.
        if (admission.InlineMode)
        {
            Logger::Log::Info("AssetIOService: started inline (JobSystem has no workers); loads run on the submitting thread");
            return;
        }

        // GE_ASSET_DECODE_MAX overrides the gate's size, for diagnostics.
        size_t maxWorkersOverride = 0;
        if (const char* env = std::getenv("GE_ASSET_DECODE_MAX"); env && env[0] != '\0')
        {
            const long v = std::strtol(env, nullptr, 10);
            if (v > 0)
                maxWorkersOverride = static_cast<size_t>(v);
        }
        // A released slot admits the next queued request.
        m_DecodeGate = std::make_shared<AssetDecodeGate>(jobSystem.GetWorkerCount(), maxWorkersOverride,
                                                         [admission = m_Admission] { AdmitWaitingRequests(admission); });
        admission.Gate = m_DecodeGate;
    }

    Logger::Log::Info("AssetIOService: started; decode gate {} of {} pool worker(s), {} of them for texture work",
                      m_DecodeGate->MaxWorkers(), jobSystem.GetWorkerCount(), m_DecodeGate->MaxTextureWorkers());
}

void AssetIOService::Stop()
{
    assert(t_ChainStepDepth == 0 && "AssetIOService::Stop runs inside a chain step, which it waits for");

    Admission& admission = *m_Admission;
    std::vector<ReadRequest> abandoned;
    std::vector<SlotToken> slots;
    {
        std::lock_guard<std::mutex> lock(admission.Mutex);
        if (!admission.Running)
            return;
        admission.Running = false;

        // Take back each chain that waits for a job: its job finds it Ended and does nothing. A chain
        // whose step runs now ends itself, as its step finds the service stopped.
        for (const std::shared_ptr<AssetLoadChain>& chain : admission.Chains)
        {
            if (!TakeBackFromWaiting(*chain))
                continue;
            abandoned.push_back(std::move(chain->Request));
            if (chain->Slot)
            {
                slots.push_back(std::move(*chain->Slot));
                chain->Slot.reset();
            }
        }
        std::erase_if(admission.Chains, [](const std::shared_ptr<AssetLoadChain>& chain)
                      { return chain->CurrentStage.load(std::memory_order_acquire) == AssetLoadChain::Stage::Ended; });

        // SubmitRead rejects once Running is false; the requests leave the lock first because
        // OnFailure re-enters AssetManager state.
        for (auto& queue : admission.Queues)
        {
            for (auto& request : queue)
                abandoned.push_back(std::move(request));
            queue.clear();
        }
    }

    for (const auto& request : abandoned)
    {
        InvokeOnFailure(request, kStoppedError);
    }
    slots.clear();

    if (!abandoned.empty())
    {
        Logger::Log::Info("AssetIOService: abandoned {} queued read(s) during shutdown", abandoned.size());
    }

    // The chain steps that ran at the take-back end their chains; none starts another job. A thread
    // inside Pool->EnqueueWork or Reads->Submit for a chain still uses them, and the owner destroys both after Stop.
    std::unique_lock<std::mutex> lock(admission.Mutex);
    admission.Changed.wait(lock, [&admission] { return admission.IsDrained(); });
}

void AssetIOService::SubmitRead(ReadRequest request)
{
    Admission& admission = *m_Admission;
    std::shared_ptr<AssetLoadChain> inlineChain;
    bool running = false;
    bool runInline = false;
    {
        std::lock_guard<std::mutex> lock(admission.Mutex);
        running = admission.Running;
        runInline = running && admission.InlineMode;
        if (runInline)
        {
            inlineChain = std::make_shared<AssetLoadChain>(std::move(request), AssetLoadChain::RunsOn::Pool);
            admission.Chains.push_back(inlineChain);
            ++admission.CallsInFlight;
        }
        else if (running)
        {
            admission.Queues[QueueLevel(request)].push_back(std::move(request));
        }
    }

    if (!running)
        // Not running: resolve inline so no waiter strands. Outside the lock: OnFailure re-enters AssetManager state.
        InvokeOnFailure(request, "Asset read rejected: AssetIOService not running");
    else if (inlineChain)
    {
        const CallsInFlightScope enqueueing{admission, 1};
        StartChain(m_Admission, inlineChain);
    }
    else
        AdmitWaitingRequests(m_Admission);
}

bool AssetIOService::CancelRequest(const std::shared_ptr<std::atomic<bool>>& cancelRequested)
{
    if (!cancelRequested)
        return false;
    std::vector<ReadRequest> removed;
    std::vector<SlotToken> slots;
    {
        std::lock_guard<std::mutex> lock(m_Admission->Mutex);
        for (auto& queue : m_Admission->Queues)
        {
            for (auto it = queue.begin(); it != queue.end();)
            {
                if (it->CancelRequested == cancelRequested)
                {
                    removed.push_back(std::move(*it));
                    it = queue.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        // A chain of this load whose decode is queued ends here. Any other stops its read; its next step sees the
        // cancel.
        std::erase_if(m_Admission->Chains,
                      [&](const std::shared_ptr<AssetLoadChain>& chain)
                      {
                          if (chain->CancelRequested != cancelRequested)
                              return false;
                          chain->StopRead->store(true, std::memory_order_release);
                          if (!chain->DecodeQueued || !TakeBackFromWaiting(*chain))
                              return false;
                          removed.push_back(std::move(chain->Request));
                          if (chain->Slot)
                          {
                              slots.push_back(std::move(*chain->Slot));
                              chain->Slot.reset();
                          }
                          return true;
                      });
    }

    // Resolve outside the queue lock: OnFailure re-enters AssetManager state
    // (promise fulfilment, in-flight bookkeeping).
    for (const auto& request : removed)
    {
        InvokeOnFailure(request, kCancelledError);
    }
    return !removed.empty();
}

size_t AssetIOService::QueueLevel(const ReadRequest& request)
{
    return std::min(static_cast<size_t>(PriorityNow(request.Priority)), kPriorityLevels - 1);
}

void AssetIOService::RequeueRaisedLoad(const std::shared_ptr<std::atomic<bool>>& load)
{
    std::lock_guard<std::mutex> lock(m_Admission->Mutex);
    for (auto& queue : m_Admission->Queues)
    {
        const auto it = std::ranges::find(queue, load, &ReadRequest::CancelRequested);
        if (it == queue.end())
            continue;
        auto& raised = m_Admission->Queues[QueueLevel(*it)];
        if (&raised == &queue)
            return;
        raised.push_back(std::move(*it));
        queue.erase(it);
        return;
    }
}

bool AssetIOService::RunLoadOnThisThread(const std::shared_ptr<std::atomic<bool>>& load)
{
    assert(!t_InNextLoadStep &&
           "AssetIOService::RunLoadOnThisThread runs inside a NextLoadStep, which it can wait for: name the read instead");

    if (!load)
        return false;
    // Held for the whole run: the service can be gone once the load has resolved.
    const std::shared_ptr<Admission> admission = m_Admission;
    std::shared_ptr<AssetLoadChain> chain;
    std::optional<SlotToken> slot;
    {
        std::unique_lock<std::mutex> lock(admission->Mutex);
        while (!chain)
        {
            admission->Changed.wait(lock, [&] { return !RunsAStep(*admission, load); });
            if (!admission->Running)
                return false;
            if (admission->BeforeTakeForTests)
                admission->BeforeTakeForTests();
            chain = TakeForCaller(*admission, load, slot);
            // A step can claim the chain between the wait and the take, because a claim takes no lock.
            if (!chain && !RunsAStep(*admission, load))
                return false;
        }
    }
    // The next queued request gets the slot: this thread is not a pool worker that the gate counts.
    slot.reset();
    if (chain->DecodeQueued)
        RunChainDecode(*admission, *chain);
    else
        RunChainStep(admission, chain);
    return true;
}

bool AssetIOService::RunsAStep(const Admission& admission, const std::shared_ptr<std::atomic<bool>>& load)
{
    return std::ranges::any_of(admission.Chains,
                               [&load](const std::shared_ptr<AssetLoadChain>& chain)
                               {
                                   return chain->CancelRequested == load &&
                                          chain->Thread == AssetLoadChain::RunsOn::Pool &&
                                          chain->CurrentStage.load(std::memory_order_acquire) ==
                                              AssetLoadChain::Stage::Running;
                               });
}

std::shared_ptr<AssetIOService::AssetLoadChain>
AssetIOService::TakeForCaller(Admission& admission, const std::shared_ptr<std::atomic<bool>>& load,
                              std::optional<SlotToken>& slot)
{
    std::shared_ptr<AssetLoadChain> taken;
    for (auto& queue : admission.Queues)
    {
        const auto it = std::ranges::find(queue, load, &ReadRequest::CancelRequested);
        if (it == queue.end())
            continue;
        taken = std::make_shared<AssetLoadChain>(std::move(*it), AssetLoadChain::RunsOn::Caller);
        queue.erase(it);
        break;
    }
    for (auto it = admission.Chains.begin(); !taken && it != admission.Chains.end(); ++it)
    {
        AssetLoadChain& queued = **it;
        // Two callers that take one load from each other would start it again without end.
        if (queued.CancelRequested != load || queued.Thread == AssetLoadChain::RunsOn::Caller ||
            !TakeBackFromWaiting(queued))
            continue;
        // A chain of its own: a read in flight still writes into the one it was taken from.
        taken = std::make_shared<AssetLoadChain>(std::move(queued.Request), AssetLoadChain::RunsOn::Caller);
        if (queued.DecodeQueued)
        {
            taken->State = std::move(queued.State);
            taken->DecodeQueued = true;
        }
        if (queued.Slot)
        {
            slot.emplace(std::move(*queued.Slot));
            queued.Slot.reset();
        }
        admission.Chains.erase(it);
        break;
    }
    if (taken)
        admission.Chains.push_back(taken);
    return taken;
}

void AssetIOService::SetBeforeTakeHookForTests(std::function<void()> hook)
{
    std::lock_guard<std::mutex> lock(m_Admission->Mutex);
    m_Admission->BeforeTakeForTests = std::move(hook);
}

size_t AssetIOService::GetQueuedReadCount() const
{
    std::lock_guard<std::mutex> lock(m_Admission->Mutex);
    size_t queued = 0;
    for (const auto& queue : m_Admission->Queues)
    {
        queued += queue.size();
    }
    return queued;
}

bool AssetIOService::TryClaim(Admission& admission, AssetDecodeGate& gate, ReadRequest& request)
{
    // Highest priority first, FIFO within a level. Skip a texture behind a full texture share: it waits without
    // a slot, and the requests behind it can start.
    bool texturesFull = false;
    for (size_t level = kPriorityLevels; level-- > 0;)
    {
        auto& queue = admission.Queues[level];
        for (auto it = queue.begin(); it != queue.end(); ++it)
        {
            const AssetDecodeGate::Work work = DecodeWork(*it);
            if (texturesFull && work == AssetDecodeGate::Work::Texture)
                continue;
            if (!gate.TryAcquire(work))
            {
                // The gate refuses other work only when it is full. Stop here: a slot released during this scan
                // goes to the request that its release admits, not to a request behind this one.
                if (work == AssetDecodeGate::Work::Other)
                    return false;
                texturesFull = true;
                continue;
            }
            request = std::move(*it);
            queue.erase(it);
            return true;
        }
    }
    return false;
}

void AssetIOService::AdmitWaitingRequests(const std::shared_ptr<Admission>& admission) noexcept
{
    std::vector<std::shared_ptr<AssetLoadChain>> admitted;
    {
        std::lock_guard<std::mutex> lock(admission->Mutex);
        const std::shared_ptr<AssetDecodeGate> gate = admission->Gate.lock();
        if (!admission->Running || !gate)
            return;
        ReadRequest request;
        while (TryClaim(*admission, *gate, request))
        {
            auto chain = std::make_shared<AssetLoadChain>(std::move(request), AssetLoadChain::RunsOn::Pool);
            chain->Slot.emplace(gate, DecodeWork(chain->Request));
            admission->Chains.push_back(chain);
            admitted.push_back(std::move(chain));
            request = {};
        }
        admission->CallsInFlight += admitted.size();
    }
    // Not under the mutex: an inline pool runs the step, which takes the mutex, on this thread.
    const CallsInFlightScope enqueueing{*admission, admitted.size()};
    for (const std::shared_ptr<AssetLoadChain>& chain : admitted)
        StartChain(admission, chain);
}

AssetIOService::CallsInFlightScope::~CallsInFlightScope()
{
    if (Count == 0)
        return;
    std::lock_guard<std::mutex> lock(Owner.Mutex);
    Owner.CallsInFlight -= Count;
    // Only Stop waits for the drain, and only once Running is false.
    if (!Owner.Running && Owner.IsDrained())
        Owner.Changed.notify_all();
}

void AssetIOService::StartChain(const std::shared_ptr<Admission>& admission,
                                const std::shared_ptr<AssetLoadChain>& chain) noexcept
{
    try
    {
        admission->Pool->EnqueueWork([admission, chain] { RunChainStep(admission, chain); }, chain->StepPriority());
    }
    catch (...)
    {
        if (ClaimFromWaiting(*chain))
            FailChain(*admission, *chain, kNotQueuedError);
    }
}

void AssetIOService::RunChainStep(const std::shared_ptr<Admission>& admission, const std::shared_ptr<AssetLoadChain>& chain)
{
    if (!ClaimFromWaiting(*chain))
        return; // another thread took the chain back
    const ChainStepScope scope;

    String error;
    try
    {
        if (chain->BatchesSubmitted > 0)
            error = TakeChainBatch(*chain);
        // A cancel that landed while the request was queued (but lost the queue-removal race to this claim)
        // still wins here: no read and no decode.
        if (error.empty() && IsCancelled(chain->Request))
            error = kCancelledError;
        if (error.empty())
        {
            AssetLoadStep step = NextStepOf(chain->Request, chain->State);
            if (!step.NamesReads())
            {
                QueueChainDecode(admission, chain);
                return;
            }
            if (chain->BatchesSubmitted == kMaxBatchesPerLoad)
                error = "Asset load of " + PathToUtf8(chain->Path) + " abandoned: its steps name more than " +
                        std::to_string(kMaxBatchesPerLoad) + " batches of reads";
            else
            {
                SubmitChainBatch(admission, chain, std::move(step));
                return;
            }
        }
    }
    catch (const std::exception& e)
    {
        error = String("An asset load step threw: ") + e.what();
    }
    catch (...)
    {
        error = "An asset load step threw an exception that is not a std::exception";
    }
    FailChain(*admission, *chain, error);
}

String AssetIOService::TakeChainBatch(AssetLoadChain& chain)
{
    ReadRequest& request = chain.Request;
    // A read that StopRead ended fails its load as cancelled: CancelRequest raised it. The failure runs once.
    const bool cancelled = std::ranges::any_of(chain.BatchResults, [](const FileSystem::FileReadResult& result)
                                               { return result.Status == FileSystem::FileReadStatus::Cancelled; });
    if (cancelled || IsCancelled(request))
        return kCancelledError;

    size_t firstFile = 0;
    if (chain.BatchReadsAsset)
    {
        const auto duration =
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - chain.ReadStart);
        ByteBuffer data;
        String error;
        if (!AcceptRead(request.Metadata, chain.BatchResults[0], data, error))
        {
            ReportRead(request, duration, 0, &error);
            return error;
        }
        ReportRead(request, duration, data.Size(), nullptr);
        chain.State.AssetBytes = std::move(data);
        firstFile = 1;
    }
    // A named file that is absent or failed is a result of its step, not a failed load.
    chain.State.Files.assign(std::make_move_iterator(chain.BatchResults.begin() + static_cast<ptrdiff_t>(firstFile)),
                             std::make_move_iterator(chain.BatchResults.end()));
    return {};
}

bool AssetIOService::PublishWaiting(Admission& admission, AssetLoadChain& chain, bool decodeQueued)
{
    // Waiting is published before the job is queued: on an inline pool, or for a fast read, that job
    // runs before the call returns. From here on the step uses only the chain's own read fields, never the
    // request, which another thread can take back now.
    std::lock_guard<std::mutex> lock(admission.Mutex);
    if (!admission.Running)
        return false;
    chain.DecodeQueued = decodeQueued;
    chain.CurrentStage.store(AssetLoadChain::Stage::Waiting, std::memory_order_release);
    ++admission.CallsInFlight;
    admission.Changed.notify_all();
    return true;
}

void AssetIOService::SubmitChainBatch(const std::shared_ptr<Admission>& admission,
                                      const std::shared_ptr<AssetLoadChain>& chain, AssetLoadStep step)
{
    ++chain->BatchesSubmitted;
    chain->BatchReadsAsset = step.ReadAsset;
    chain->BatchFiles = std::move(step.Files);
    chain->Batch.clear();
    if (step.ReadAsset)
        chain->Batch.push_back({.Path = &chain->Path, .Bytes = FileSystem::FileRead::kToEnd,
                                .Retry = FileSystem::ReadRetry::SaveWindow});
    for (AssetLoadFile& file : chain->BatchFiles)
    {
        file.Read.Path = &file.Path;
        chain->Batch.push_back(file.Read);
    }
    chain->BatchResults.clear();
    chain->BatchResults.resize(chain->Batch.size());
    chain->ReadStart = std::chrono::steady_clock::now();
    if (!PublishWaiting(*admission, *chain, false))
    {
        FailChain(*admission, *chain, kStoppedError);
        return;
    }
    {
        // Not under the mutex: Submit can run the read and its continuation, which takes the mutex, on this thread.
        const CallsInFlightScope submitting{*admission, 1};
        if (chain->Thread == AssetLoadChain::RunsOn::Pool)
        {
            try
            {
                admission->Reads->Submit(std::span<const FileSystem::FileRead>(chain->Batch),
                                         std::span<FileSystem::FileReadResult>(chain->BatchResults),
                                         chain->ReadPriority(), chain->StopRead,
                                         [admission, chain] { RunChainStep(admission, chain); });
            }
            catch (...)
            {
                // The step ends the chain only when it takes the chain back from Waiting. Else another thread or
                // the read's continuation has the chain.
                if (ClaimFromWaiting(*chain))
                    throw;
            }
            return;
        }
        admission->Reads->ReadOnThisThread(chain->Batch, chain->BatchResults, chain->StopRead.get());
    }
    RunChainStep(admission, chain);
}

bool AssetIOService::ClaimFromWaiting(AssetLoadChain& chain)
{
    auto waiting = AssetLoadChain::Stage::Waiting;
    return chain.CurrentStage.compare_exchange_strong(waiting, AssetLoadChain::Stage::Running, std::memory_order_acq_rel);
}

bool AssetIOService::TakeBackFromWaiting(AssetLoadChain& chain)
{
    auto waiting = AssetLoadChain::Stage::Waiting;
    if (!chain.CurrentStage.compare_exchange_strong(waiting, AssetLoadChain::Stage::Ended, std::memory_order_acq_rel))
        return false;
    // Only the thread that has the chain raises it: the step of a chain that another thread claimed reads with it.
    chain.StopRead->store(true, std::memory_order_release);
    return true;
}

void AssetIOService::QueueChainDecode(const std::shared_ptr<Admission>& admission,
                                      const std::shared_ptr<AssetLoadChain>& chain)
{
    if (!PublishWaiting(*admission, *chain, true))
    {
        FailChain(*admission, *chain, kStoppedError);
        return;
    }
    {
        const CallsInFlightScope queueing{*admission, 1};
        if (chain->Thread == AssetLoadChain::RunsOn::Pool)
        {
            // The priority orders the queue only; the gate slot taken at the claim is what bounds
            // running occupancy: priority cannot preempt a cook that already holds a worker.
            try
            {
                admission->Pool->EnqueueWork([admission, chain] { RunChainDecode(*admission, *chain); },
                                             chain->StepPriority());
            }
            catch (...)
            {
                if (ClaimFromWaiting(*chain))
                    throw;
            }
            return;
        }
    }
    RunChainDecode(*admission, *chain);
}

void AssetIOService::RunChainDecode(Admission& admission, AssetLoadChain& chain)
{
    {
        std::lock_guard<std::mutex> lock(admission.Mutex);
        if (!ClaimFromWaiting(chain))
            return; // another thread took the chain back
        // Out of the list: Stop does not wait for a decode, and no thread takes this load any more.
        RemoveChain(admission, chain);
    }

    SharedPtr<Asset> asset;
    String error;
    try
    {
        // The decode takes the files the steps gave it through ReadAssetDecodeInputFile.
        AssetDecodeInputFiles inputs{.Files = std::move(chain.State.DecodeFiles), .Plan = std::move(chain.State.Plan)};
        const ScopedAssetDecodeInputFiles published(&inputs);
        asset = chain.Request.ProcessData(chain.State.AssetBytes ? std::move(*chain.State.AssetBytes) : ByteBuffer());
    }
    catch (const std::exception& e)
    {
        error = String("The decode threw: ") + e.what();
    }
    catch (...)
    {
        error = "The decode threw an exception that is not a std::exception";
    }
    // Before the callbacks, which can resolve the load for a thread that then stops the service.
    chain.Slot.reset();
    if (error.empty())
        InvokeOnDecoded(chain.Request, asset);
    else
        InvokeOnFailure(chain.Request, error);
    chain.Request = {};
}

void AssetIOService::FailChain(Admission& admission, AssetLoadChain& chain, const String& error)
{
    {
        // A caller of RunLoadOnThisThread stops its wait before OnFailure runs: the owner's callbacks can wait
        // for a lock that the caller holds.
        std::lock_guard<std::mutex> lock(admission.Mutex);
        chain.CurrentStage.store(AssetLoadChain::Stage::Failing, std::memory_order_release);
        admission.Changed.notify_all();
    }
    InvokeOnFailure(chain.Request, error);
    // The slot goes back outside the mutex: its release admits the next requests.
    chain.Slot.reset();
    chain.Request = {};

    std::lock_guard<std::mutex> lock(admission.Mutex);
    chain.CurrentStage.store(AssetLoadChain::Stage::Ended, std::memory_order_release);
    RemoveChain(admission, chain);
}

void AssetIOService::RemoveChain(Admission& admission, const AssetLoadChain& chain)
{
    std::erase_if(admission.Chains, [&chain](const std::shared_ptr<AssetLoadChain>& live) { return live.get() == &chain; });
    // Only Stop waits for the drain, and only once Running is false.
    if (!admission.Running && admission.IsDrained())
        admission.Changed.notify_all();
}

} // namespace GameEngine
