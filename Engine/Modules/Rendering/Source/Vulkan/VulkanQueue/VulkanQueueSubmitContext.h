#pragma once

#include "Rendering/Core/Handle.h"
#include "Types/InlineVector.h"

#include <vulkan/vulkan.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>

namespace GameEngine
{
namespace Rendering
{

/// What an upload outside the render graph writes. A staged buffer copy runs in the transfer role, and a texture
/// upload runs in the graphics role.
enum class UploadKind : uint8_t
{
    Buffer,
    Texture
};
inline constexpr size_t kUploadKindCount = 2;

/// A timeline value that a submit must wait on before its work can read an upload.
struct UploadWait
{
    UploadKind Kind = UploadKind::Buffer;
    VkSemaphore Semaphore = VK_NULL_HANDLE;
    uint64_t Value = 0;
};
using UploadWaits = InlineVector<UploadWait, kUploadKindCount>;

/// The single point through which every SUBMISSION and PRESENTATION on one PHYSICAL Vulkan
/// queue passes. Not every operation: the teardown and swapchain-recreation paths still call
/// vkQueueWaitIdle on the raw queue handles outside it.
///
/// Two Vulkan rules make this a per-physical-queue object rather than a per-QueueType one:
/// VkQueue is an externally-synchronised parameter to every call that takes it, and the values
/// one queue signals on a timeline semaphore must strictly increase. Both properties belong to
/// the queue the work actually runs on, and this device's roles do not map one-to-one onto
/// queues: presentation always resolves to the graphics queue, the compute and transfer roles
/// resolve to a single shared family whenever that family is the most dedicated candidate for
/// both, and either role falls back to graphics when no dedicated family exists. Keyed on
/// QueueType, every one of those aliases would run concurrently under separate locks against
/// separate counters — which is the same queue, unsynchronised.
///
/// The counter lives here rather than beside the queue handle because allocating a value and
/// submitting it are one indivisible step. Allocate outside the lock and two threads read the
/// same value, both signal it, and the first to complete releases the second's command buffers
/// while they are still executing — a duplicate signal is also invalid Vulkan in its own right.
class QueueSubmitContext
{
public:
    /// What a submit did. Both fields matter: a device with no timeline semaphore submits
    /// successfully while signalling nothing, which is not the same as a failed submit even
    /// though neither yields a value work can be retired against.
    struct SubmitResult
    {
        bool Submitted = false;      ///< The vkQueueSubmit itself succeeded.
        uint64_t SignalledValue = 0; ///< Timeline value this submit signalled; 0 when it signalled none.
    };

    QueueSubmitContext() = default;
    QueueSubmitContext(const QueueSubmitContext&) = delete;
    QueueSubmitContext& operator=(const QueueSubmitContext&) = delete;

    /// Binds the queue and the timeline it signals. `timelineSemaphore` may be VK_NULL_HANDLE on
    /// devices without timeline semaphores; such a queue still serialises its operations, but
    /// SubmitAndSignal allocates no values and reports none.
    void Bind(VkQueue queue, SemaphoreHandle timeline, VkSemaphore timelineSemaphore)
    {
        std::lock_guard<std::mutex> lock(m_SubmitMutex);
        m_Queue = queue;
        m_Timeline = timeline;
        m_TimelineSemaphore = timelineSemaphore;
        m_LastSignalled.store(0, std::memory_order_release);
        ResetUploads();
    }

    /// Drops the queue, the timeline and the counter. A device rebuild invalidates every handle
    /// and creates fresh semaphores starting at 0, so the counter must restart with them.
    void Unbind()
    {
        std::lock_guard<std::mutex> lock(m_SubmitMutex);
        m_Queue = VK_NULL_HANDLE;
        m_Timeline = {};
        m_TimelineSemaphore = VK_NULL_HANDLE;
        m_LastSignalled.store(0, std::memory_order_release);
        ResetUploads();
    }

    /// The binding these four read is written only by Bind/Unbind, under the submit mutex,
    /// which they do not take. Sound because binding happens only during initial bringup —
    /// before any submitting thread exists — and during device rebuild, which runs on the
    /// render-loop tick outside the frame's submit phases and holds m_DeviceRebuildMutex
    /// EXCLUSIVE, quiescing the shared-lock upload workers.
    ///
    /// The rebuild mutex alone is NOT the guarantor: it excludes only shared-lock holders,
    /// and the worker submit path (TextureService::GetOrUpload -> ExecuteCommandLists) never
    /// takes it. A NEW reader on any thread that could overlap a rebuild would be a data race.
    VkQueue Queue() const { return m_Queue; }
    SemaphoreHandle Timeline() const { return m_Timeline; }
    VkSemaphore TimelineSemaphore() const { return m_TimelineSemaphore; }
    bool HasTimeline() const { return m_TimelineSemaphore != VK_NULL_HANDLE; }

    /// How far this queue has been submitted to: the value the most recent successful submit
    /// signalled. Monotonic and published with release ordering, so a reader racing a submit
    /// sees either that submit's value or the previous one, never a torn or unpublished one.
    ///
    /// Work is retired against the value SubmitAndSignal *returned*, never against this. This
    /// answers "how far has this queue been submitted to" and nothing more: by the time a
    /// caller reads it, another thread's submit may already have advanced it past its own.
    uint64_t LastSignalled() const { return m_LastSignalled.load(std::memory_order_acquire); }

    /// Submits work that signals this queue's timeline.
    ///
    /// `submitFn(uint64_t signalValue) -> bool` must issue exactly one vkQueueSubmit and return
    /// whether it succeeded. When `signalValue` is non-zero the submit MUST signal this queue's
    /// timeline to exactly that value; when it is zero the queue has no timeline and the submit
    /// must signal none. `submitFn` runs with this queue's mutex held, so it must not submit to
    /// — or lock — any other queue.
    ///
    /// The returned value is published only on success, so a failed submit leaves the counter
    /// where it was and the next submit reuses the value: nothing may wait on, or retire
    /// against, a value the GPU will never signal.
    template <typename SubmitFn>
    SubmitResult SubmitAndSignal(SubmitFn&& submitFn)
    {
        std::lock_guard<std::mutex> lock(m_SubmitMutex);

        const bool hasTimeline = m_TimelineSemaphore != VK_NULL_HANDLE;
        const uint64_t signalValue =
            hasTimeline ? m_LastSignalled.load(std::memory_order_relaxed) + 1 : 0;

        if (!submitFn(signalValue))
            return {};

        if (hasTimeline)
            m_LastSignalled.store(signalValue, std::memory_order_release);

        return {true, signalValue};
    }

    /// Records that the submit of an upload signalled `value` on this queue's timeline. Keeps the
    /// highest value published, so publishers that race on different threads need no lock.
    void PublishUpload(UploadKind kind, uint64_t value)
    {
        std::atomic<uint64_t>& published = m_LatestUpload[static_cast<size_t>(kind)];
        uint64_t latest = published.load(std::memory_order_relaxed);
        while (latest < value &&
               !published.compare_exchange_weak(latest, value, std::memory_order_release, std::memory_order_relaxed))
        {
        }
    }

    /// The highest upload value of `kind` published on this queue's timeline; 0 when none.
    uint64_t LatestUpload(UploadKind kind) const
    {
        return m_LatestUpload[static_cast<size_t>(kind)].load(std::memory_order_acquire);
    }

    /// Call only inside `submitFn`. Returns `latestUpload` when no earlier submit on this queue
    /// waited on it, else 0. One wait covers every later submit on the same queue.
    uint64_t UploadWaitFor(UploadKind kind, uint64_t latestUpload) const
    {
        return latestUpload > m_UploadWaited[static_cast<size_t>(kind)] ? latestUpload : 0;
    }

    /// Call only inside `submitFn`, after the submit that waited on `waits` succeeded.
    void NoteUploadsWaited(const UploadWaits& waits)
    {
        for (const UploadWait& wait : waits)
        {
            uint64_t& waited = m_UploadWaited[static_cast<size_t>(wait.Kind)];
            if (wait.Value > waited)
                waited = wait.Value;
        }
    }

    /// Runs `queueOp()` with this queue's mutex held, for the operations that consume no
    /// timeline value: fence-only frame markers, bring-up submits, and presentation. Consuming a
    /// value here would leave a hole the timeline never reaches, hanging every later wait on it.
    ///
    /// Presentation belongs here because vkQueuePresentKHR takes the same externally-synchronised
    /// VkQueue that vkQueueSubmit does.
    template <typename QueueOp>
    decltype(auto) WithQueueLocked(QueueOp&& queueOp)
    {
        std::lock_guard<std::mutex> lock(m_SubmitMutex);
        return queueOp();
    }

private:
    // A new timeline starts at 0, so no value of the old one may stay.
    void ResetUploads()
    {
        for (std::atomic<uint64_t>& latest : m_LatestUpload)
            latest.store(0, std::memory_order_release);
        m_UploadWaited = {};
    }

    VkQueue m_Queue = VK_NULL_HANDLE;
    SemaphoreHandle m_Timeline;
    VkSemaphore m_TimelineSemaphore = VK_NULL_HANDLE;
    // Written only under m_SubmitMutex, which is what makes allocate-and-publish indivisible.
    // Atomic so LastSignalled() readers never serialise against a submit in flight.
    std::atomic<uint64_t> m_LastSignalled{0};
    // Highest upload value of each kind on this queue's timeline. A buffer upload publishes without the submit mutex.
    std::array<std::atomic<uint64_t>, kUploadKindCount> m_LatestUpload{};
    // Highest value of each kind, on the timeline of the queue that uploads it, that a submit here waited on.
    // Read and written only under m_SubmitMutex.
    std::array<uint64_t, kUploadKindCount> m_UploadWaited{};
    std::mutex m_SubmitMutex;
};

/// The uploads that the next submit on `waiter` must wait on: none when no upload is new to that queue. `buffers` and
/// `textures` are the queues that run each kind. `textures` is null for a submit that reads no uploaded texture. A
/// queue is in order with its own texture uploads and does not wait on them. Call only inside `waiter`'s submitFn.
inline UploadWaits OwedUploadWaits(const QueueSubmitContext& waiter, const QueueSubmitContext& buffers,
                                   const QueueSubmitContext* textures)
{
    UploadWaits waits;
    if (const uint64_t value = waiter.UploadWaitFor(UploadKind::Buffer, buffers.LatestUpload(UploadKind::Buffer)))
        waits.PushBack({UploadKind::Buffer, buffers.TimelineSemaphore(), value});
    if (textures && textures != &waiter)
    {
        const uint64_t latest = textures->LatestUpload(UploadKind::Texture);
        if (const uint64_t value = waiter.UploadWaitFor(UploadKind::Texture, latest))
            waits.PushBack({UploadKind::Texture, textures->TimelineSemaphore(), value});
    }
    return waits;
}

} // namespace Rendering
} // namespace GameEngine
