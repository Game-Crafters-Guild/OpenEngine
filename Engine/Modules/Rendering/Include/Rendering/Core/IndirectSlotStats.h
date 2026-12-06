/**
 * @file IndirectSlotStats.h
 * @brief The command slots that each pass's indirect-count draws reserve in one app frame.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

/// An indirect-count draw reserves maxDrawCount command slots before the GPU count is known. Each pass sums
/// its draws in a Tally on its stack and adds one row at scope exit. The tally counts only while a reader
/// asks (StartCounting), so a frame that nobody asked for takes no lock and copies nothing.
class IndirectSlotStats
{
  public:
    /// The indirect-count draws of one pass in one app frame. The slice key (viewId, cascadeIndex,
    /// phase) finds the GPU-written count, a frame late, in GPUDrawStreamBuilder::GetShadowArcStats.
    struct Pass
    {
        const char* pass          = ""; // static text: a pass name, never a temporary string
        uint32_t    viewId        = 0;
        uint8_t     cascadeIndex  = 0xFFu; // GPUDrawStreamBuilder::kCascadeIndexNone
        uint8_t     phase         = 0;     // GPUDrawStreamBuilder::SlicePhase
        uint32_t    draws         = 0;
        uint64_t    reservedSlots = 0;
    };
    /// The passes of one app frame that issued indirect-count draws, in the order they finished, and their sums.
    struct Frame
    {
        std::vector<Pass> passes;
        uint32_t          draws         = 0;
        uint64_t          reservedSlots = 0;
    };

    /// Sums one pass's indirect-count draws and adds them to the app frame at scope exit.
    /// It does nothing while the tally is off or when stats is null.
    class Tally
    {
      public:
        Tally(IndirectSlotStats* stats, const char* pass, uint32_t viewId, uint8_t cascadeIndex, uint8_t phase)
            : m_Stats(stats && stats->m_Counting.load(std::memory_order_relaxed) ? stats : nullptr)
        {
            m_Pass.pass         = pass;
            m_Pass.viewId       = viewId;
            m_Pass.cascadeIndex = cascadeIndex;
            m_Pass.phase        = phase;
        }
        ~Tally()
        {
            if (m_Stats && m_Pass.draws != 0u)
                m_Stats->Add(m_Pass);
        }
        Tally(const Tally&)            = delete;
        Tally& operator=(const Tally&) = delete;
        void Add(uint32_t maxDrawCount)
        {
            if (!m_Stats)
                return;
            ++m_Pass.draws;
            m_Pass.reservedSlots += maxDrawCount;
        }

      private:
        IndirectSlotStats* m_Stats = nullptr;
        Pass               m_Pass;
    };

    /// A reader asks for the tally. It starts at the next EndFrame. It stops, and its reading
    /// empties, at the kFramesPerAsk-th EndFrame after the last ask. Any thread can call it.
    void StartCounting();
    /// True from the first EndFrame after an ask until the tally stops.
    bool IsCounting() const;
    /// Ends the app frame: its passes become the reading, and the next frame starts empty.
    /// RenderServices::BeginWorldDrawFrame calls it once per app frame.
    void EndFrame();
    /// A copy of the last ended app frame. Empty until a counted frame ends, and after the tally stops.
    Frame Read() const;

  private:
    friend struct IndirectSlotStatsTestAccess;

    // The app frame ends that one ask keeps the tally on for: about one minute at 120 frames a second,
    // so a reader's next request, seconds later, finds a counted frame. The get_render_stats tool text
    // states this number.
    static constexpr uint32_t kFramesPerAsk = 7200u;

    // Passes can record on job workers, so this takes the lock. Only Tally calls it.
    void Add(const Pass& pass);

    // The frame ends left before the tally stops. An ask sets it, and only EndFrame lowers it.
    std::atomic<uint32_t> m_FramesAsked{0u};
    // Changes only in EndFrame, so every pass of one frame sees the same value.
    std::atomic<bool>     m_Counting{false};
    mutable std::mutex    m_Mutex;
    Frame                 m_Recording;
    Frame                 m_Reading;
};

} // namespace Rendering
} // namespace GameEngine
