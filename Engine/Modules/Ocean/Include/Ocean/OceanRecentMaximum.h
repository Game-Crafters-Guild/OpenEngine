#pragma once

#include <algorithm>
#include <chrono>

namespace GameEngine::Ocean
{

/// Running maximum of a sampled value over the last one to two windows, in two back-to-back buckets of one window
/// each, with no stored samples. A gap longer than two windows forgets everything older.
class OceanRecentMaximum
{
public:
    using Clock = std::chrono::steady_clock;

    explicit OceanRecentMaximum(Clock::duration window = std::chrono::seconds(1)) : m_Window(window) {}

    void Add(float value, Clock::time_point now)
    {
        Roll(now);
        m_Current = m_HasSamples ? std::max(m_Current, value) : value;
        m_HasSamples = true;
    }

    /// False until the first sample, and once every sample is older than two windows.
    bool Get(Clock::time_point now, float& outMaximum)
    {
        Roll(now);
        if (!m_HasSamples)
            return false;
        outMaximum = std::max(m_Current, m_Previous);
        return true;
    }

private:
    void Roll(Clock::time_point now)
    {
        if (!m_HasSamples)
        {
            m_BucketStart = now;
            return;
        }
        if (now - m_BucketStart < m_Window)
            return;
        const bool adjacent = now - m_BucketStart < 2 * m_Window;
        m_Previous = adjacent ? m_Current : 0.0f;
        m_HasSamples = adjacent;
        m_Current = 0.0f;
        m_BucketStart = now;
    }

    Clock::duration m_Window;
    Clock::time_point m_BucketStart{};
    float m_Current = 0.0f;
    float m_Previous = 0.0f;
    bool m_HasSamples = false;
};

} // namespace GameEngine::Ocean
