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
#include <memory>
#include <mutex>
#include <vector>

namespace JobSystem
{
class TaskHandle;
class WorkStealingThreadPool;
} // namespace JobSystem

namespace GameEngine::FileSystem
{
class FileReadQueue;
} // namespace GameEngine::FileSystem

namespace GameEngine
{

class AssetDecodeGate;

/**
 * @brief The read front-end of asset loads: admits each request at its priority when the decode
 * gate has a slot for it, reads its file and submits its decode to the JobSystem.
 *
 * Every request runs as a chain of jobs: step jobs on the pool (NextLoadStep, under the no-file
 * mark) and the batches of reads they name on the FileReadQueue ("File reads" channel, with the
 * hot-reload save window), then the decode submit. A chain runs one job at a time, and no job of
 * it blocks a JobSystem worker on the disk. The service starts no thread of its own. The
 * decode's TaskHandle is the load's completion and cancellation surface.
 *
 * Exactly one of OnSubmitted / OnFailure fires for every accepted request:
 * OnSubmitted after the decode is submitted, OnFailure when no decode will ever exist
 * (read failure, JobSystem shutdown gate, service stopped). SubmitRead on a stopped
 * service fails the request inline on the calling thread.
 *
 * Shutdown ordering: Stop() must run before the FileReadQueue and the JobSystem pool shut
 * down. A decode submit that loses the race against pool shutdown returns an invalid handle
 * and is routed to OnFailure.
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
        AssetLoadPriority Priority = AssetLoadPriority::Normal;

        // Shared cancel flag (the in-flight load's CancelRequested). Checked
        // when the request is claimed, after the read and before each of
        // its decode inputs, and once more before the decode is
        // submitted: a cancelled request resolves through OnFailure and never
        // produces a decode job. Null = not cancellable.
        std::shared_ptr<std::atomic<bool>> CancelRequested;

        // Parses and registers the asset from the raw file bytes. Runs as a pool job,
        // JobPriority::Awaited for an Awaited load and JobPriority::Background for every other level;
        // the return value becomes the decode handle's result (null = processing failure).
        Function<SharedPtr<Asset>(ByteBuffer)> ProcessData;

        // The load's step (AssetParser::NextLoadStep): the chain calls it with the load state until it
        // names no read, then submits the decode. Null = ReadTheAssetThenDecode.
        Function<AssetLoadStep(AssetLoadState&)> NextLoadStep;

        // Invoked on the chain's step right after the decode is
        // submitted, with its TaskHandle — the caller's cancellation surface.
        Function<void(const JobSystem::TaskHandle&)> OnSubmitted;

        // Invoked when no decode will ever be submitted: read failure or pool
        // shutdown gate (the chain's step), a request
        // taken back by Stop() (stopping thread), or SubmitRead on a
        // stopped service (calling thread). The owner must resolve the load
        // here.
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
     * queued request and a chain whose step or read is queued or whose read is in flight.
     * Each fails through OnFailure on the calling thread and submits no decode. Then wait for the
     * chain steps that run now. Idempotent. Never call it from a chain step (asserted in Debug).
     */
    void Stop();

    /**
     * @brief Enqueue a read at the request's priority (FIFO within a level,
     * among the requests the decode gate admits; see Admission).
     * On a stopped service the request's OnFailure fires inline instead.
     */
    void SubmitRead(ReadRequest request);

    /**
     * @brief Remove the queued reads for one cancelled load: only requests
     * whose CancelRequested is the given flag object (the load generation's
     * identity) are removed; each removed request resolves through OnFailure
     * on the calling thread. The identity match keeps a stale canceller from
     * withdrawing a newer load of the same GUID, whose requests carry a fresh
     * flag. Exactly-once holds by ownership: a request is either claimed
     * (and resolved by its chain) or removed here, never both. A chain
     * of the load stops its read if the read has not ended, and its next step
     * fails it as cancelled: no decode is submitted.
     * @return True when at least one queued request was removed.
     */
    bool CancelRequest(const GUID& guid, const std::shared_ptr<std::atomic<bool>>& cancelRequested);

    /**
     * @brief Accepted reads that are not claimed yet, summed over every priority
     * level. A request leaves this count when it is admitted (its chain starts), which
     * is the point from which CancelRequest can no longer withdraw it.
     */
    size_t GetQueuedReadCount() const;

    /**
     * @brief The gate every decode claimed here takes a slot from, which texture
     * cooks take their helper slots from too (TextureCookWorkers); set by Start,
     * null in inline mode (no workers to protect) and before Start.
     */
    std::shared_ptr<AssetDecodeGate> GetDecodeGate() const { return m_DecodeGate; }

  private:
    static constexpr size_t kPriorityLevels = 4; // AssetLoadPriority Low..Awaited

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
        // Stop waits on it until IsDrained().
        std::condition_variable Changed;
        std::deque<ReadRequest> Queues[kPriorityLevels]; // not admitted; indexed by AssetLoadPriority
        std::vector<std::shared_ptr<AssetLoadChain>> Chains; // claimed and not ended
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
    // take it (an allocation fails), the chain ends with an error unless Stop took it back.
    static void StartChain(const std::shared_ptr<Admission>& admission,
                           const std::shared_ptr<AssetLoadChain>& chain) noexcept;
    // Moves `chain` from Waiting to Running; false when Stop or another job of the chain moved it first.
    static bool ClaimFromWaiting(AssetLoadChain& chain);
    // One job of a chain: its first step, or the continuation of its batch. It takes the batch's results,
    // asks the load's step for the next batch and submits it, or submits the decode. Does nothing when
    // Stop took the chain back.
    static void RunChainStep(const std::shared_ptr<Admission>& admission, const std::shared_ptr<AssetLoadChain>& chain);
    // Moves the results of the batch that ended into the chain's load state. Empty when they are accepted,
    // else why the load fails.
    static String TakeChainBatch(AssetLoadChain& chain);
    // Puts the reads of `step` on the read queue as one batch; ends the chain instead when the service stops.
    static void SubmitChainBatch(const std::shared_ptr<Admission>& admission, const std::shared_ptr<AssetLoadChain>& chain,
                                 AssetLoadStep step);
    // Submits the decode with the load state. Empty when the decode was submitted, else why not.
    static String SubmitChainDecode(Admission& admission, AssetLoadChain& chain);
    // Calls OnFailure with `error` (none when empty), gives back the slot and removes the chain.
    static void EndChain(Admission& admission, AssetLoadChain& chain, const String& error);

    std::shared_ptr<Admission> m_Admission = std::make_shared<Admission>();
    std::shared_ptr<AssetDecodeGate> m_DecodeGate; // set in Start(); null in inline mode
};

} // namespace GameEngine
