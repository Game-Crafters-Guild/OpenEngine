#include "ECS/SystemWaveTrace.h"

#include <algorithm>
#include <chrono>

#if defined(__APPLE__)
#include <os/signpost.h>
#endif

namespace GameEngine::ECS
{

namespace
{
#if defined(__APPLE__)
os_log_t SignpostLog()
{
    static const os_log_t log = os_log_create("com.gameengine.ecs", "SystemWaves");
    return log;
}

// A fresh interval id while a recording has the log enabled; 0 otherwise.
uint64 BeginSignpostId()
{
    const os_log_t log = SignpostLog();
    return os_signpost_enabled(log) ? os_signpost_id_generate(log) : 0;
}
#endif

// `requested` cut in proportion until kFrameCapacity frames of it fit kRingByteBudget.
SystemWaveTrace::FrameCapacity FitRingBudget(SystemWaveTrace::FrameCapacity requested)
{
    constexpr uint64 kFrameBudget = SystemWaveTrace::kRingByteBudget / SystemWaveTrace::kFrameCapacity;
    const uint64 frameBytes = requested.Waves * sizeof(SystemWaveTrace::WaveSample) +
                              requested.Systems * sizeof(SystemWaveTrace::SystemSample);
    if (frameBytes <= kFrameBudget)
        return requested;
    return {requested.Waves * kFrameBudget / frameBytes, requested.Systems * kFrameBudget / frameBytes};
}
} // namespace

uint64 SystemWaveTrace::NowNs()
{
    return static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

SystemWaveTrace::SystemWaveTrace() = default;
SystemWaveTrace::~SystemWaveTrace() = default;

void SystemWaveTrace::SetEnabled(bool enable)
{
    if (enable == IsEnabled())
        return;
    if (enable)
    {
#if GE_DEBUG_INSTRUMENTATION
        if (!m_StampAuditLogs)
            m_StampAuditLogs = std::make_unique<std::unique_ptr<StampAuditLog>[]>(kMaxAuditedSlots);
#endif
        m_ResetPending = true;
    }
    m_Enabled.store(enable, std::memory_order_relaxed);
}

void SystemWaveTrace::Clear()
{
    m_ResetPending = true;
}

uint64 SystemWaveTrace::GetFramesRecorded() const
{
    return m_ResetPending ? 0 : m_FramesRecorded;
}

void SystemWaveTrace::CopyFrames(FrameSet& out, size_t maxFrames) const
{
    out.Frames.clear();
    out.Waves.clear();
    out.Systems.clear();
    if (m_ResetPending)
        return;
    const uint64 available = std::min<uint64>(m_FramesRecorded, kFrameCapacity);
    const uint64 count = std::min<uint64>(available, maxFrames);
    const uint64 first = m_FramesRecorded - count;
    size_t waves = 0;
    size_t systems = 0;
    for (uint64 index = first; index < m_FramesRecorded; ++index)
    {
        const Frame& frame = m_Frames[index % kFrameCapacity];
        waves += frame.Waves.size();
        systems += frame.Systems.size();
    }
    // Reserved first, so that the spans below stay valid.
    out.Frames.reserve(static_cast<size_t>(count));
    out.Waves.reserve(waves);
    out.Systems.reserve(systems);
    for (uint64 index = first; index < m_FramesRecorded; ++index)
    {
        const Frame& source = m_Frames[index % kFrameCapacity];
        Frame& copy = out.Frames.emplace_back(source);
        const size_t firstWave = out.Waves.size();
        const size_t firstSystem = out.Systems.size();
        out.Waves.insert(out.Waves.end(), source.Waves.begin(), source.Waves.end());
        out.Systems.insert(out.Systems.end(), source.Systems.begin(), source.Systems.end());
        copy.Waves = std::span<WaveSample>(out.Waves.data() + firstWave, source.Waves.size());
        copy.Systems = std::span<SystemSample>(out.Systems.data() + firstSystem, source.Systems.size());
    }
}

void SystemWaveTrace::Reset(FrameCapacity capacity)
{
    m_Capacity = capacity;
    m_Frames.resize(kFrameCapacity);
    m_Waves.resize(static_cast<size_t>(kFrameCapacity * capacity.Waves));
    m_Systems.resize(static_cast<size_t>(kFrameCapacity * capacity.Systems));
    m_FramesRecorded = 0;
    m_CutToBudget = false;
    m_ResetPending = false;
#if GE_DEBUG_INSTRUMENTATION
    ResetStampAuditReports();
#endif
}

SystemWaveTrace::Frame& SystemWaveTrace::BeginFrame(uint64 publishedJobs, FrameCapacity capacity)
{
    const FrameCapacity fitted = FitRingBudget(capacity);
    // A raised step cap gives a larger capacity: the ring grows, and its frames are dropped.
    if (m_ResetPending || fitted.Waves > m_Capacity.Waves || fitted.Systems > m_Capacity.Systems)
        Reset(fitted);
    m_CutToBudget = m_CutToBudget || fitted.Waves < capacity.Waves || fitted.Systems < capacity.Systems;
    const size_t ringSlot = static_cast<size_t>(m_FramesRecorded % kFrameCapacity);
    Frame& frame = m_Frames[ringSlot];
    frame.Index = m_FramesRecorded;
    frame.PublishedAtBegin = publishedJobs;
    frame.PublishedAtEnd = publishedJobs;
    frame.WaveForkPublishes = 0;
    frame.DroppedWaves = 0;
    frame.DroppedSystems = 0;
    frame.Waves = std::span<WaveSample>(m_Waves.data() + ringSlot * static_cast<size_t>(m_Capacity.Waves), 0);
    frame.Systems = std::span<SystemSample>(m_Systems.data() + ringSlot * static_cast<size_t>(m_Capacity.Systems), 0);
    frame.BeginNs = NowNs();
    frame.EndNs = frame.BeginNs;
    return frame;
}

void SystemWaveTrace::EndFrame(Frame& frame, uint64 publishedJobs)
{
    frame.EndNs = NowNs();
    frame.PublishedAtEnd = publishedJobs;
    // A clear during this frame: its slots may name a different system now, so the
    // frame is dropped with the rest when the next frame resets the ring.
    if (!m_ResetPending)
        ++m_FramesRecorded;
}

SystemWaveTrace::WaveSample* SystemWaveTrace::BeginWave(Frame& frame, uint32 planWave, uint32 systemCount)
{
    if (frame.Waves.size() >= m_Capacity.Waves)
    {
        ++frame.DroppedWaves;
        frame.DroppedSystems += systemCount;
        return nullptr;
    }
    frame.Waves = std::span<WaveSample>(frame.Waves.data(), frame.Waves.size() + 1);
    WaveSample& wave = frame.Waves.back();
    wave = WaveSample{};
    wave.PlanWave = planWave;
    wave.FirstSystem = static_cast<uint32>(frame.Systems.size());
#if defined(__APPLE__)
    m_WaveSignpost = BeginSignpostId();
    if (m_WaveSignpost != 0)
        os_signpost_interval_begin(SignpostLog(), m_WaveSignpost, "Wave", "wave %u", planWave);
#endif
    wave.BeginNs = NowNs();
    return &wave;
}

void SystemWaveTrace::EndWave(Frame& frame, WaveSample& wave)
{
    wave.EndNs = NowNs();
    wave.SystemCount = static_cast<uint32>(frame.Systems.size()) - wave.FirstSystem;
#if defined(__APPLE__)
    if (m_WaveSignpost != 0)
        os_signpost_interval_end(SignpostLog(), m_WaveSignpost, "Wave", "%u systems, %u forks",
                                 wave.SystemCount, static_cast<uint32>(wave.Forks));
    m_WaveSignpost = 0;
#endif
}

SystemWaveTrace::SystemSample* SystemWaveTrace::AddSystem(Frame& frame, const WaveSample& wave, uint32 slot)
{
    if (frame.Systems.size() >= m_Capacity.Systems)
    {
        ++frame.DroppedSystems;
        return nullptr;
    }
    frame.Systems = std::span<SystemSample>(frame.Systems.data(), frame.Systems.size() + 1);
    SystemSample& sample = frame.Systems.back();
    sample = SystemSample{};
    sample.Slot = slot;
    sample.Wave = static_cast<uint32>(&wave - frame.Waves.data());
#if GE_DEBUG_INSTRUMENTATION
    if (slot < kMaxAuditedSlots && !m_StampAuditLogs[slot])
        m_StampAuditLogs[slot] = std::make_unique<StampAuditLog>();
#endif
    return &sample;
}

#if GE_DEBUG_INSTRUMENTATION
StampAuditLog* SystemWaveTrace::GetStampAuditLog(uint32 slot) const
{
    return m_StampAuditLogs && slot < kMaxAuditedSlots ? m_StampAuditLogs[slot].get() : nullptr;
}

void SystemWaveTrace::ResetStampAuditReports()
{
    for (size_t slot = 0; slot < kMaxAuditedSlots; ++slot)
    {
        if (m_StampAuditLogs[slot])
            m_StampAuditLogs[slot]->ResetReports();
    }
}
#endif

SystemWaveTrace::BodyInterval::BodyInterval([[maybe_unused]] const char* systemName)
{
#if defined(__APPLE__)
    m_Id = BeginSignpostId();
    if (m_Id != 0)
        os_signpost_interval_begin(SignpostLog(), m_Id, "System", "%{public}s", systemName ? systemName : "");
#endif
}

SystemWaveTrace::BodyInterval::~BodyInterval()
{
#if defined(__APPLE__)
    if (m_Id != 0)
        os_signpost_interval_end(SignpostLog(), m_Id, "System");
#endif
}

SystemWaveTrace::JoinInterval::JoinInterval([[maybe_unused]] uint32 planWave, [[maybe_unused]] uint32 forks)
{
#if defined(__APPLE__)
    m_Id = BeginSignpostId();
    if (m_Id != 0)
        os_signpost_interval_begin(SignpostLog(), m_Id, "Join", "wave %u, %u forks", planWave, forks);
#endif
}

SystemWaveTrace::JoinInterval::~JoinInterval()
{
#if defined(__APPLE__)
    if (m_Id != 0)
        os_signpost_interval_end(SignpostLog(), m_Id, "Join");
#endif
}

} // namespace GameEngine::ECS
