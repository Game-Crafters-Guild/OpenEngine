#pragma once

// Clips synthesized in memory for the audio tests: decoded through the same
// miniaudio path production WAVs take, with no disk or asset registry.

#include "Types/Types.h"

#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>

namespace AudioTestSupport
{

inline void AppendLittleEndian16(GameEngine::Vector<GameEngine::uint8>& output, std::uint16_t value)
{
    output.push_back(static_cast<GameEngine::uint8>(value & 0xFFu));
    output.push_back(static_cast<GameEngine::uint8>((value >> 8) & 0xFFu));
}

inline void AppendLittleEndian32(GameEngine::Vector<GameEngine::uint8>& output, std::uint32_t value)
{
    AppendLittleEndian16(output, static_cast<std::uint16_t>(value & 0xFFFFu));
    AppendLittleEndian16(output, static_cast<std::uint16_t>(value >> 16));
}

inline void AppendLittleEndian64(GameEngine::Vector<GameEngine::uint8>& output, std::uint64_t value)
{
    AppendLittleEndian32(output, static_cast<std::uint32_t>(value & 0xFFFFFFFFu));
    AppendLittleEndian32(output, static_cast<std::uint32_t>(value >> 32));
}

inline void AppendTag(GameEngine::Vector<GameEngine::uint8>& output, std::string_view tag)
{
    for (const char character : tag)
    {
        output.push_back(static_cast<GameEngine::uint8>(character));
    }
}

// Frames of the default tone: 0.5 s at 8 kHz.
inline constexpr std::uint32_t kTestToneFrames = 4000;

// A valid 16-bit 8 kHz PCM RIFF WAV. Defaults to a 0.5 s 440 Hz mono sine tone
// (a multiple of 200 frames holds whole periods of the tone); when constantSample
// is set, every channel of every frame carries that sample value.
inline GameEngine::Vector<GameEngine::uint8> MakeTestToneWav(
    std::uint32_t frameCount = kTestToneFrames,
    std::uint16_t channelCount = 1,
    std::optional<std::int16_t> constantSample = std::nullopt)
{
    constexpr std::uint32_t kSampleRate = 8000;
    constexpr std::uint16_t kPcmFormatTag = 1;
    constexpr std::uint16_t kBitsPerSample = 16;
    const std::uint16_t bytesPerFrame = static_cast<std::uint16_t>(channelCount * (kBitsPerSample / 8u));
    const std::uint32_t dataBytes = frameCount * bytesPerFrame;

    GameEngine::Vector<GameEngine::uint8> wav;
    wav.reserve(44u + dataBytes);

    AppendTag(wav, "RIFF");
    AppendLittleEndian32(wav, 36u + dataBytes);
    AppendTag(wav, "WAVE");
    AppendTag(wav, "fmt ");
    AppendLittleEndian32(wav, 16u);
    AppendLittleEndian16(wav, kPcmFormatTag);
    AppendLittleEndian16(wav, channelCount);
    AppendLittleEndian32(wav, kSampleRate);
    AppendLittleEndian32(wav, kSampleRate * bytesPerFrame);
    AppendLittleEndian16(wav, bytesPerFrame);
    AppendLittleEndian16(wav, kBitsPerSample);
    AppendTag(wav, "data");
    AppendLittleEndian32(wav, dataBytes);

    // 200 frames hold 11 periods of the tone: the samples repeat exactly, at any length.
    constexpr std::uint32_t kRepeatFrames = 200;
    for (std::uint32_t frameIndex = 0; frameIndex < frameCount; ++frameIndex)
    {
        std::int16_t sample = 0;
        if (constantSample.has_value())
        {
            sample = *constantSample;
        }
        else
        {
            const float seconds = static_cast<float>(frameIndex % kRepeatFrames) / static_cast<float>(kSampleRate);
            const float wave = std::sin(2.0f * 3.14159265f * 440.0f * seconds);
            sample = static_cast<std::int16_t>(wave * 0.25f * 32767.0f);
        }
        for (std::uint16_t channelIndex = 0; channelIndex < channelCount; ++channelIndex)
        {
            AppendLittleEndian16(wav, static_cast<std::uint16_t>(sample));
        }
    }
    return wav;
}

} // namespace AudioTestSupport
