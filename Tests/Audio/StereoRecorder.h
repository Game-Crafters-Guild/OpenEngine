#pragma once

// Records the mix for the audio tests that read a ramp: the output capture callback hands it every
// block that the device callback mixed. It runs on the Silent output, so no audio device opens.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace AudioTestSupport
{

// The first two channels of every frame mixed between Start and Stop, up to its capacity. The
// audio thread writes; Stop gives the frames of the blocks that the audio thread finished.
class StereoRecorder
{
  public:
    struct Recording
    {
        std::vector<float> Left;
        std::vector<float> Right;
    };

    explicit StereoRecorder(std::size_t capacityFrames) : m_Left(capacityFrames), m_Right(capacityFrames) {}

    void OnBlock(const float* samples, std::uint32_t frameCount, std::uint32_t channels)
    {
        m_FramesSeen.fetch_add(frameCount, std::memory_order_relaxed);
        if (channels < 2 || !m_Recording.load(std::memory_order_acquire))
            return;
        std::uint64_t state = m_State.load(std::memory_order_acquire);
        std::size_t count = CountOf(state);
        for (std::uint32_t frame = 0; frame < frameCount && count < m_Left.size(); ++frame, ++count)
        {
            m_Left[count] = samples[static_cast<std::uint64_t>(frame) * channels];
            m_Right[count] = samples[static_cast<std::uint64_t>(frame) * channels + 1];
        }
        // A Start during this block raised the generation: the block belongs to the last
        // recording, so its count is dropped.
        m_State.compare_exchange_strong(state, (state & kGenerationMask) | count, std::memory_order_release,
                                        std::memory_order_relaxed);
    }

    // Frames of every block mixed since the recorder was made, recorded or not.
    std::uint64_t FramesSeen() const { return m_FramesSeen.load(std::memory_order_relaxed); }

    void Start()
    {
        const std::uint64_t generation = m_State.load(std::memory_order_relaxed) & kGenerationMask;
        m_State.store(generation + kGenerationStep, std::memory_order_release);
        m_Recording.store(true, std::memory_order_release);
    }

    Recording Stop()
    {
        m_Recording.store(false, std::memory_order_release);
        const auto count = static_cast<std::ptrdiff_t>(CountOf(m_State.load(std::memory_order_acquire)));
        return Recording{std::vector<float>(m_Left.begin(), m_Left.begin() + count),
                         std::vector<float>(m_Right.begin(), m_Right.begin() + count)};
    }

  private:
    // The state holds the generation in its high 32 bits and the frame count in its low 32 bits.
    static constexpr std::uint64_t kGenerationStep = std::uint64_t{1} << 32;
    static constexpr std::uint64_t kGenerationMask = ~(kGenerationStep - 1);

    static std::size_t CountOf(std::uint64_t state) { return static_cast<std::size_t>(state & ~kGenerationMask); }

    std::vector<float> m_Left;
    std::vector<float> m_Right;
    std::atomic<bool> m_Recording{false};
    std::atomic<std::uint64_t> m_State{0};
    std::atomic<std::uint64_t> m_FramesSeen{0};
};

} // namespace AudioTestSupport
