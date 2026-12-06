// Test seams of AudioAsset. They stay off the public AudioAsset.h, which games include.

#pragma once

#include <cstddef>

namespace GameEngine
{

/// Overrides the decoded PCM byte cap for AudioAsset loads until destroyed.
/// Zero restores the production cap.
class ScopedMaxDecodedPcmBytesForTesting
{
public:
    explicit ScopedMaxDecodedPcmBytesForTesting(size_t maxDecodedPcmBytes);
    ~ScopedMaxDecodedPcmBytesForTesting();

    ScopedMaxDecodedPcmBytesForTesting(const ScopedMaxDecodedPcmBytesForTesting&) = delete;
    ScopedMaxDecodedPcmBytesForTesting& operator=(const ScopedMaxDecodedPcmBytesForTesting&) = delete;

private:
    size_t m_PreviousCapBytes = 0;
};

} // namespace GameEngine
