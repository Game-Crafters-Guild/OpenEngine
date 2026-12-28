#pragma once

#include "AssetCore/Asset.h"
#include "AssetCore/AssetTypes.h"
#include "AssetCore/GUID.h"
#include "Assets/AssetLoadStep.h"
#include "Types/ByteBuffer.h"
#include "Types/Types.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace JobSystem
{
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine::FileSystem
{
class FileReadQueue;
} // namespace GameEngine::FileSystem

namespace GameEngine
{

class AssetDecodeGate;
struct SlotToken;

/**
 * @brief Runs asset loads: admits each request at its priority when the decode gate has a slot
 * for it, reads its file and decodes it on the JobSystem.
 *
 * Every request runs as a chain of jobs: step jobs on the pool (NextLoadStep, under the no-file
 * mark) and the batches of reads they name on the FileReadQueue ("File reads" channel, with the
 * hot-reload save window), then the decode job. A chain runs one job at a time, and no job of
 * it blocks a JobSystem worker on the disk. The service starts no thread of its own. A thread
 * that must have the asset now runs what is left of the chain itself (RunLoadOnThisThread).
 *
 * Exactly one of OnDecoded / OnFailure fires for every accepted request:
 * OnDecoded after the decode ran, OnFailure when no decode will ever run
 * (read failure, cancellation, service stopped) or when it threw. SubmitRead on a stopped
 * service fails the request inline on the calling thread.
 *
 * Shutdown ordering: Stop() must run before the FileReadQueue and the JobSystem pool shut
 * down. It does not wait for a decode that runs.
 *
 * When the pool runs in inline mode (0 workers, e.g. single-threaded wasm), the decode gate is
 * not armed: SubmitRead runs the chain's steps, its reads and its decode on the calling thread.
 */
class AssetIOService
{
  public:
    struct ReadRequest
    {
        GUID AssetGuid;
        AssetMetadata Metadata;
        // Shared with the load's owner, which can raise it while the load runs (RequeueRaisedLoad). Each job and
        // each read of the load takes it when it is queued. Null = Normal.
        std::shared_ptr<const std::atomic<AssetLoadPriority>> Priority;

        // Shared cancel flag (the in-flight load's CancelRequested). Checked
        // when the request is claimed, after the read and before each of
        // its decode inputs, and once more before the decode is
        // queued: a cancelled request resolves through OnFailure and never
        // produces a decode job. Null = not cancellable, and not to be run by
        // RunLoadOnThisThread.
        std::shared_ptr<std::atomic<bool>> CancelRequested;

        // Parses and registers the asset from the raw file bytes. Runs as a pool job,
        // JobPriority::Awaited for an Awaited load and JobPriority::Background for every other level,
        // or on the caller of RunLoadOnThisThread. OnDecoded gets the return value
        // (null = processing failure).
        Function<SharedPtr<Asset>(ByteBuffer)> ProcessData;

        // The load's step (AssetParser::NextLoadStep): the chain calls it with the load state until it
        // names no read, then queues the decode. Null = ReadTheAssetThenDecode.
        Function<AssetLoadStep(AssetLoadState&)> NextLoadStep;

        // Invoked on the decode's thread with what ProcessData returned. The owner
        // must resolve the load here. Null = ProcessData does it.
        Function<void(const SharedPtr<Asset>&)> OnDecoded;

        // Invoked when ProcessData gave no result: read failure (the chain's
        // step), a decode that threw (its thread), a request taken back by Stop()
        // or CancelRequest() (calling thread), or SubmitRead on a stopped service
        // (calling thread). The owner must resolve the load here.
        Function<void(const String& error)> OnFailure;
    };

    AssetIOService() = default;
    ~AssetIOService();

    AssetIOService(const AssetIOService&) = delete;
    AssetIOService& operator=(const AssetIOService&) = delete;

    /**
     * @brief Start on the pool of `reads`: chains read on `reads`. Starts no thread; on a pool in
     * inline mode the chains run on the SubmitRead caller.
     */
    void Start(FileSystem::FileReadQueue& reads);

    /**
     * @brief Stop accepting requests and take back every request that does not run now: a
     * queued request and a chain whose step, read or decode is queued or whose read is in flight.
     * Each fails through OnFailure on the calling thread and does not decode. Then wait for the
     * chain steps that run now, not for a decode that runs. Idempotent. Never call it from a chain
     * step (asserted in Debug).
     */
    void Stop();

    /**
     * @brief Enqueue a read at the request's priority (FIFO within a level,
     * among the requests the decode gate admits; see Admission).
     * On a stopped service the request's OnFailure fires inline instead.
     */
    void SubmitRead(ReadRequest request);

    /**
     * @brief Take back the queued requests and the queued decode of one cancelled
     * load: only requests whose CancelRequested is the given flag object (the load
     * generation's identity, which follows it through a GUID remap) are taken; each
     * resolves through OnFailure on the calling thread. The identity match keeps a stale
     * canceller from withdrawing a newer load of the same GUID, whose requests carry a fresh
     * flag. Exactly-once holds by ownership: a request is either run
     * (and resolved by its chain) or taken back here, never both. A chain
     * of the load that still reads stops its read, and its next step
     * fails it as cancelled: no decode is queued.
     * @return True when at least one request was taken back.
     */
    bool CancelRequest(const std::shared_ptr<std::atomic<bool>>& cancelRequested);

    /**
     * @brief Put the queued request of one load at the level of its raised Priority, behind the requests that wait
     * there. The owner raises Priority first, then calls this with the load's CancelRequested.
     *
     * An admitted load has no queued request: each job and read that it queues from now on takes the new priority,
     * and one that waits already keeps its lane. Those are at most one for each slot of the decode gate.
     */
    void RequeueRaisedLoad(const std::shared_ptr<std::atomic<bool>>& load);

    /**
     * @brief Run what is left of one load on the calling thread, for a thread that must have the asset now.
     *
     * Takes the load whose CancelRequested is `load` when it is not admitted yet, or when its step, its read or
     * its decode waits for a thread, and runs its steps, its reads and its decode here, without a decode-gate
     * slot: the caller waits for no other load and for no worker. A step that runs now ends first (a step reads
     * no file). Legal on any thread, a pool worker and a decode included; not inside a NextLoadStep.
     *
     * @return True when this call ran the load to its OnDecoded or OnFailure, or lost it to Stop() or
     * CancelRequest(), which failed it. False when the load has ended, or when its decode or another caller of
     * this function runs it: the caller then waits for that thread.
     */
    bool RunLoadOnThisThread(const std::shared_ptr<std::atomic<bool>>& load);

    /**
     * @brief Accepted reads that are not claimed yet, summed over every priority
     * level. A request leaves this count when it is admitted (its chain starts).
     */
    size_t GetQueuedReadCount() const;

    /// Test hook: run `hook` in RunLoadOnThisThread each time after it found no running step of its load and before
    /// it takes the load. The service's mutex is held, and a worker can claim the load meanwhile: a claim takes no
    /// lock. Pass an empty function to clear it.
    void SetBeforeTakeHookForTests(std::function<void()> hook);

    /**
     * @brief The gate that each decode on a pool worker takes a slot from, which texture
     * cooks take their helper slots from too (TextureCookWorkers); set by Start,
     * null in inline mode (no workers to protect) and before Start.
     */
    std::shared_ptr<AssetDecodeGate> GetDecodeGate() const { return m_DecodeGate; }

  private:
    static constexpr size_t kPriorityLevels = 4; // AssetLoadPriority Low..Awaited

    // The queue of a request that waits: its load's priority now.
    static size_t QueueLevel(const ReadRequest& request);

    struct AssetLoadChain; // one admitted request (AssetIOService.cpp)

    // The request queue: level first, then arrival. A request is admitted with its slot in the decode gate
    // (AssetDecodeGate), under this mutex, when a request is queued and when a slot is released; its chain then
    // starts. A claim skips the queued requests whose class has no free slot in the gate.
    //
    // The gate caps how many pool workers asset work occupies at once. The
    // frame's ECS waves run on the SAME pool; Background priority only orders
    // the queue — it cannot preempt a running cook. A cold-asset storm (bulk
    // import: hundreds of texture/model cooks) otherwise occupies every worker,
    // and the main thread, which runs its own wave's jobs while it waits in
    // SystemManager::UpdateWaveBased, runs every forked system of the frame
    // serially for the storm's duration.
    // Texture decodes, and the helper bands of their cooks, take only the gate's
    // texture share: a texture decode that misses the cook cache holds its slot
    // for the whole cook, minutes for a large texture, so without the share a
    // cook storm fills the gate and a short decode the frame waits on (a material
    // during scene resolve) queues behind whole cooks. Texture work therefore
    // never takes the slots those decodes need.
    //
    // Shared with the gate, whose release admits the next requests, and with the jobs
    // of each chain; both can run after this service is gone.
    struct Admission
    {
        std::mutex Mutex;
        // Stop waits on it until IsDrained(), RunLoadOnThisThread until the step of its load ends.
        std::condition_variable Changed;
        std::deque<ReadRequest> Queues[kPriorityLevels]; // not admitted; indexed by AssetLoadPriority
        std::vector<std::shared_ptr<AssetLoadChain>> Chains; // claimed and not decoding or ended
        // Calls of Pool->EnqueueWork and Reads->Submit for a chain that Stop can take back, counted under
        // the mutex with the chain's Waiting store and ended by a CallsInFlightScope. Stop waits for zero:
        // the owner destroys the pool and the queue after Stop.
        size_t CallsInFlight = 0;
        bool Running = false;
        bool InlineMode = false; // set in Start(); the chains run on the SubmitRead caller
        // Set in Start(). Used only while Running: Stop() runs before the queue and the pool stop.
        JobSystem::WorkStealingThreadPool* Pool = nullptr;
        FileSystem::FileReadQueue* Reads = nullptr;
        std::weak_ptr<AssetDecodeGate> Gate; // weak: the gate's release callback owns this block
        std::function<void()> BeforeTakeForTests; // SetBeforeTakeHookForTests

        // No chain is listed and no call is in flight. Mutex held.
        bool IsDrained() const { return Chains.empty() && CallsInFlight == 0; }
    };

    // Ends `Count` calls of Admission::CallsInFlight when it leaves its scope.
    struct CallsInFlightScope
    {
        Admission& Owner;
        size_t Count;
        ~CallsInFlightScope();
    };

    // The highest-priority queued request that the gate admits now (FIFO within a level), taking its slot;
    // false when none is admissible. Admission::Mutex held.
    static bool TryClaim(Admission& admission, AssetDecodeGate& gate, ReadRequest& request);

    // On each arrival and slot release: admits the queued requests in order while the gate has slots, and
    // puts each one's first step on the pool. noexcept: a slot's
    // release calls it from a destructor; an allocation that fails while a request is admitted ends the process.
    static void AdmitWaitingRequests(const std::shared_ptr<Admission>& admission) noexcept;
    // Puts the first step of `chain` on the pool (inline on the caller in inline mode). When the pool cannot
    // take it (an allocation fails), the chain ends with an error unless another thread took it back.
    static void StartChain(const std::shared_ptr<Admission>& admission,
                           const std::shared_ptr<AssetLoadChain>& chain) noexcept;
    // Moves `chain` from Waiting to Running; false when another thread took it back or another job of it moved
    // it first.
    static bool ClaimFromWaiting(AssetLoadChain& chain);
    // Ends `chain` for a thread that takes its load back, and stops its read: its queued job then does nothing.
    // False, with the chain untouched, when a step of it runs or it failed. Admission::Mutex held; the caller moves
    // the request and the slot out and removes the chain.
    static bool TakeBackFromWaiting(AssetLoadChain& chain);
    // A step of `load` runs on a thread that is not a caller of RunLoadOnThisThread. Admission::Mutex held.
    static bool RunsAStep(const Admission& admission, const std::shared_ptr<std::atomic<bool>>& load);
    // The load `load` for RunLoadOnThisThread, in a listed chain of its own that runs on its caller; null when no
    // part of the load waits for a thread. `slot` gets the slot of the chain it was taken from.
    // Admission::Mutex held.
    static std::shared_ptr<AssetLoadChain> TakeForCaller(Admission& admission,
                                                         const std::shared_ptr<std::atomic<bool>>& load,
                                                         std::optional<SlotToken>& slot);
    // One job of a chain: its first step, or the continuation of its batch. It takes the batch's results,
    // asks the load's step for the next batch and submits it, or queues the decode. Does nothing when
    // another thread took the chain back.
    static void RunChainStep(const std::shared_ptr<Admission>& admission, const std::shared_ptr<AssetLoadChain>& chain);
    // Moves the results of the batch that ended into the chain's load state. Empty when they are accepted,
    // else why the load fails.
    static String TakeChainBatch(AssetLoadChain& chain);
    // Moves a chain whose step runs to Waiting for its next job, and counts the call that queues that job.
    // False when the service stops.
    static bool PublishWaiting(Admission& admission, AssetLoadChain& chain, bool decodeQueued);
    // Puts the reads of `step` on the read queue as one batch, or reads them here when the chain runs on its
    // caller; ends the chain instead when the service stops.
    static void SubmitChainBatch(const std::shared_ptr<Admission>& admission, const std::shared_ptr<AssetLoadChain>& chain,
                                 AssetLoadStep step);
    // Puts the decode of the load state on the pool, or runs it here when the chain runs on its caller; ends the
    // chain instead when the service stops.
    static void QueueChainDecode(const std::shared_ptr<Admission>& admission, const std::shared_ptr<AssetLoadChain>& chain);
    // The decode job: removes the chain from the list, decodes and resolves the request. Does nothing when another
    // thread took the chain back.
    static void RunChainDecode(Admission& admission, AssetLoadChain& chain);
    // Calls OnFailure with `error`, gives back the slot and removes the chain.
    static void FailChain(Admission& admission, AssetLoadChain& chain, const String& error);
    // Removes `chain` from the list. Admission::Mutex held.
    static void RemoveChain(Admission& admission, const AssetLoadChain& chain);

    std::shared_ptr<Admission> m_Admission = std::make_shared<Admission>();
    std::shared_ptr<AssetDecodeGate> m_DecodeGate; // set in Start(); null in inline mode
};

} // namespace GameEngine
