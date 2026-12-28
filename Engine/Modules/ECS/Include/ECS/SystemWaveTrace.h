#pragma once

#include "ECS/StampAudit.h"
#include "Types/Types.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <span>
#include <vector>

namespace GameEngine::ECS
{

/**
 * @brief A SystemManager's record of how its waves ran: per frame, when each
 * wave began and ended, which systems it forked onto the job pool and when
 * each fork was published and joined, when and on which thread each system
 * body ran, and how many jobs each body and each wave's publish loop
 * published.
 *
 * Off by default. The first traced frame after SetEnabled(true) or Clear()
 * sizes a ring of kFrameCapacity frames for the capacity that its caller
 * gives (SystemManager gives the whole plan at the step cap of that frame),
 * cut to fit kRingByteBudget. A later frame that gives a larger capacity
 * clears the ring and sizes it again. Only then can the ring allocate, and
 * only when it grows. Other traced frames write into the ring's next slot
 * and allocate nothing. While it is off,
 * SystemManager::Update pays one relaxed load per frame. With
 * GE_DEBUG_INSTRUMENTATION, a traced frame also counts each system's change
 * marks and false marks (ECS/StampAudit.h); the first traced updates of a
 * system make and grow its audit log, and then the log allocates nothing.
 * Gaps, makespans and waits are derived by the reader from the stamps;
 * nothing derived is stored.
 *
 * Threads: the frame, its waves and its fork records are written by the
 * thread that calls SystemManager::Update. A system sample is written by the
 * thread that runs the body, into a sample no other thread writes, and the
 * wave's join orders those writes before the frame is published. CopyFrames
 * must therefore run on the thread that calls Update, outside Update (the
 * editor reads it from a debug request, between frames); it never sees a
 * frame being written.
 *
 * On macOS each traced wave, join and system body is also an os_signpost
 * interval (subsystem "com.gameengine.ecs", category "SystemWaves") while an
 * Instruments recording has the log enabled.
 */
class SystemWaveTrace
{
  public:
    static constexpr size_t kFrameCapacity = 256;
    // The most bytes that the samples of the ring's frames use. A frame that needs more drops the waves
    // and system updates past its share and counts them. The wave and system blocks grow apart and never
    // shrink, so after plans of different shapes the ring can keep up to twice this.
    static constexpr uint64 kRingByteBudget = uint64{32} << 20;
    // SystemSample::Worker for a body run on the thread that calls Update.
    static constexpr uint16 kCallerThread = 0xFFFF;
#if GE_DEBUG_INSTRUMENTATION
    // System slots with a stamp audit log; a system in a later slot is not audited.
    static constexpr size_t kMaxAuditedSlots = 1024;
#endif

    // Steady-clock nanoseconds since its epoch.
    static uint64 NowNs();

    /// One system update inside a traced frame.
    struct SystemSample
    {
        uint32 Slot = 0;      // the system's SystemManager slot
        uint32 Wave = 0;      // index into Frame::Waves
        uint64 PublishNs = 0; // when its fork was published; 0 for a body run inline
        uint64 BeginNs = 0;
        uint64 EndNs = 0;
        // Jobs published on the body's thread while it ran, including those of
        // jobs its own participating Wait ran inline (PublishCountScope).
        uint32 Publishes = 0;
        uint16 Worker = kCallerThread; // the compute worker that ran it, or kCallerThread
#if GE_DEBUG_INSTRUMENTATION
        // Chunk columns the body marked changed, and how many of them it left equal
        // (StampAuditLog::UpdateCounts). Both 0 past kMaxAuditedSlots.
        uint32 StampedChunks = 0;
        uint32 FalseStamps = 0;
#endif
    };

    /// One wave of the plan inside a traced frame.
    struct WaveSample
    {
        uint32 PlanWave = 0;    // index into the execution plan's Waves
        uint32 FirstSystem = 0; // its first entry in Frame::Systems
        uint32 SystemCount = 0; // its entries in Frame::Systems (enabled systems that ran)
        uint16 Forks = 0;       // systems published to the job pool
        uint16 Joins = 0;       // Wait calls (one per forked range; an exclusive system splits ranges)
        uint64 BeginNs = 0;
        uint64 EndNs = 0;
        uint64 JoinWaitNs = 0;  // summed time the calling thread spent in those Waits
    };

    /// One SystemManager::Update.
    struct Frame
    {
        uint64 Index = 0; // frames traced since the trace was last cleared
        uint64 BeginNs = 0;
        uint64 EndNs = 0;
        // WorkStealingThreadPool::GetPublishedJobCount at BeginNs and EndNs:
        // jobs published by every thread in between, this frame's included.
        uint64 PublishedAtBegin = 0;
        uint64 PublishedAtEnd = 0;
        // Pool tasks the waves' publish loops published: at most one per fork,
        // since a Run the fork-task budget refuses publishes none while a visit
        // to its counter's queue is pending.
        uint32 WaveForkPublishes = 0;
        // Waves and system updates that ran past the frame's capacity, unrecorded.
        // Each system of a dropped wave is a dropped system.
        uint32 DroppedWaves = 0;
        uint32 DroppedSystems = 0;
        // The recorded waves and system updates, in the order they began. They point
        // into the trace's ring, or into the FrameSet that CopyFrames filled.
        std::span<WaveSample> Waves;
        std::span<SystemSample> Systems;
    };

    /// The most waves and system updates that one traced frame records.
    struct FrameCapacity
    {
        uint64 Waves = 0;
        uint64 Systems = 0;
    };

    /// Recorded frames that CopyFrames copied out of the ring, oldest first, with the
    /// samples that their spans point into. Move only: a copy would point into its source.
    struct FrameSet
    {
        std::vector<Frame> Frames;
        std::vector<WaveSample> Waves;
        std::vector<SystemSample> Systems;

        FrameSet() = default;
        FrameSet(const FrameSet&) = delete;
        FrameSet& operator=(const FrameSet&) = delete;
        FrameSet(FrameSet&&) = default;
        FrameSet& operator=(FrameSet&&) = default;
    };

    SystemWaveTrace();
    ~SystemWaveTrace();
    SystemWaveTrace(const SystemWaveTrace&) = delete;
    SystemWaveTrace& operator=(const SystemWaveTrace&) = delete;

    bool IsEnabled() const { return m_Enabled.load(std::memory_order_relaxed); }

    /// Turns tracing on or off. Turning it on clears the ring, and the next traced
    /// frame sizes it; turning it off keeps the recorded frames readable.
    /// Call on the thread that calls SystemManager::Update, outside Update.
    void SetEnabled(bool enable);

    /// Drops every recorded frame, and the next traced frame sizes the ring again.
    /// SystemManager calls it whenever its system set or its plan changes, because a
    /// frame names systems by slot and waves by plan index. A clear during a traced
    /// frame (a system installed from inside an update) drops that frame too.
    void Clear();

    /// Frames recorded since the last clear, the ones overwritten included.
    uint64 GetFramesRecorded() const;

    /// The waves and system updates that each frame of the ring holds; 0 before a
    /// traced frame sizes the ring.
    FrameCapacity GetFrameCapacity() const { return m_Capacity; }

    /// True when a traced frame since the last reset asked for more than kRingByteBudget holds,
    /// so that frame dropped waves and system updates. False after a clear or a reset.
    bool IsCutToBudget() const { return !m_ResetPending && m_CutToBudget; }

    /// Copies up to `maxFrames` of the newest recorded frames and their samples into
    /// `out`, oldest first, replacing its contents. See the class comment for the
    /// thread it must run on.
    void CopyFrames(FrameSet& out, size_t maxFrames) const;

    // Recording, for SystemManager. BeginFrame returns the frame to fill; the caller
    // checked IsEnabled(). The first frame after SetEnabled(true) or Clear() sizes
    // the ring for `capacity`, cut to kRingByteBudget. A later frame whose cut
    // `capacity` is larger than the ring's clears the ring and sizes it again.
    Frame& BeginFrame(uint64 publishedJobs, FrameCapacity capacity);
    void EndFrame(Frame& frame, uint64 publishedJobs);
    // Null when the frame's waves are at capacity: the wave and its `systemCount`
    // systems are counted in DroppedWaves and DroppedSystems.
    WaveSample* BeginWave(Frame& frame, uint32 planWave, uint32 systemCount);
    void EndWave(Frame& frame, WaveSample& wave);
    // The sample of the system in `slot`, which only the thread that runs its body
    // writes; null when the frame's systems are at capacity (counted in DroppedSystems).
    SystemSample* AddSystem(Frame& frame, const WaveSample& wave, uint32 slot);

#if GE_DEBUG_INSTRUMENTATION
    /// The stamp audit log of the system in `slot` (ECS/StampAudit.h), or null past kMaxAuditedSlots.
    /// AddSystem makes it on the thread that calls Update before the body runs. Its false-mark
    /// runs reset when the trace is armed or cleared.
    StampAuditLog* GetStampAuditLog(uint32 slot) const;
#endif

    /// The os_signpost interval of one system body, or nothing off macOS or
    /// while no recording has the log enabled.
    class BodyInterval
    {
      public:
        explicit BodyInterval(const char* systemName);
        ~BodyInterval();
        BodyInterval(const BodyInterval&) = delete;
        BodyInterval& operator=(const BodyInterval&) = delete;

#if defined(__APPLE__)
      private:
        uint64 m_Id = 0;
#endif
    };

    /// The os_signpost interval of one wave's join.
    class JoinInterval
    {
      public:
        JoinInterval(uint32 planWave, uint32 forks);
        ~JoinInterval();
        JoinInterval(const JoinInterval&) = delete;
        JoinInterval& operator=(const JoinInterval&) = delete;

#if defined(__APPLE__)
      private:
        uint64 m_Id = 0;
#endif
    };

  private:
    // Sizes the ring for `capacity` (cut to the budget already) and starts it empty; on the thread
    // that calls Update, between frames. It allocates only when `capacity` is above every earlier
    // capacity: kFrameCapacity x (capacity.Waves x sizeof(WaveSample) + capacity.Systems x sizeof(SystemSample)).
    void Reset(FrameCapacity capacity);
#if GE_DEBUG_INSTRUMENTATION
    // Resets every log's false-mark runs; on the thread that calls Update, while no body runs.
    void ResetStampAuditReports();
#endif

    std::atomic<bool> m_Enabled{false};
    // The ring: frame N holds the samples at N % kFrameCapacity times the capacity.
    std::vector<Frame> m_Frames;
    std::vector<WaveSample> m_Waves;
    std::vector<SystemSample> m_Systems;
    FrameCapacity m_Capacity;
    uint64 m_FramesRecorded = 0;
    // A traced frame since the last reset asked for more than kRingByteBudget holds.
    bool m_CutToBudget = false;
    // Set by SetEnabled(true) and Clear(): the next BeginFrame resets and sizes the ring.
    bool m_ResetPending = false;
#if GE_DEBUG_INSTRUMENTATION
    // One log for each audited slot, made by AddSystem; the table is made when the trace is first armed.
    std::unique_ptr<std::unique_ptr<StampAuditLog>[]> m_StampAuditLogs;
#endif
#if defined(__APPLE__)
    // The os_signpost id of the wave in flight; 0 when none is open.
    uint64 m_WaveSignpost = 0;
#endif
};

} // namespace GameEngine::ECS
