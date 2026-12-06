#pragma once

// The instrument of the audio tests that read the mix: the output capture callback hands it every
// block that the device callback mixed. It runs on the Silent output, so no audio device opens.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <thread>

namespace AudioTestSupport
{

// Written from the audio thread, read from the test thread.
struct OutputProbe
{
    std::atomic<std::uint64_t> Blocks{0};
    std::atomic<std::uint32_t> Channels{0};
    // The loudest sample of every channel, of the first channel (left) and of the second (right).
    std::atomic<float> MaxPeak{0.0f};
    std::atomic<float> LeftPeak{0.0f};
    std::atomic<float> RightPeak{0.0f};

    void OnBlock(const float* samples, std::uint32_t frameCount, std::uint32_t channels)
    {
        float all = 0.0f;
        float left = 0.0f;
        float right = 0.0f;
        for (std::uint32_t frame = 0; frame < frameCount; ++frame)
        {
            for (std::uint32_t channel = 0; channel < channels; ++channel)
            {
                const float level = std::fabs(samples[static_cast<std::uint64_t>(frame) * channels + channel]);
                all = std::max(all, level);
                if (channel == 0)
                    left = std::max(left, level);
                else if (channel == 1)
                    right = std::max(right, level);
            }
        }
        Raise(MaxPeak, all);
        Raise(LeftPeak, left);
        Raise(RightPeak, right);
        Channels.store(channels, std::memory_order_relaxed);
        Blocks.fetch_add(1, std::memory_order_release);
    }

    void ResetPeaks()
    {
        MaxPeak.store(0.0f, std::memory_order_relaxed);
        LeftPeak.store(0.0f, std::memory_order_relaxed);
        RightPeak.store(0.0f, std::memory_order_relaxed);
    }

    // False when the device did not deliver `count` more blocks before `timeout`.
    bool WaitForBlocks(std::uint64_t count, std::chrono::milliseconds timeout) const
    {
        constexpr auto kPollInterval = std::chrono::milliseconds(5);
        const std::uint64_t target = Blocks.load(std::memory_order_acquire) + count;
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (Blocks.load(std::memory_order_acquire) < target)
        {
            if (std::chrono::steady_clock::now() > deadline)
                return false;
            std::this_thread::sleep_for(kPollInterval);
        }
        return true;
    }

  private:
    static void Raise(std::atomic<float>& peak, float level)
    {
        float previous = peak.load(std::memory_order_relaxed);
        while (level > previous && !peak.compare_exchange_weak(previous, level, std::memory_order_relaxed))
        {
        }
    }
};

} // namespace AudioTestSupport
