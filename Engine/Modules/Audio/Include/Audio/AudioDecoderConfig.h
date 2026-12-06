#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include <miniaudio.h>

namespace GameEngine::Audio
{

// The miniaudio decoder configuration every engine decode uses: float output at the source's
// own channel count and rate, with the decoding backends miniaudio does not carry itself (Ogg
// Vorbis, through libvorbis). A decoder initialised from ma_decoder_config_init alone cannot
// read an .ogg clip.
ma_decoder_config MakeDecoderConfig();

// Returns the format name when `extension` (dotted, e.g. ".aac" or ".m4a") is an audio
// format that the engine does not decode, or an empty view otherwise.
[[nodiscard]] std::string_view FindUnsupportedAudioExtensionFormat(std::string_view extension);

// Formats the refusal message for an audio format that the engine does not decode.
// Uses `assetName` when non-empty, otherwise `assetPath`'s file stem.
[[nodiscard]] std::string FormatUnsupportedAudioMessage(std::string_view assetName,
                                                        const std::filesystem::path& assetPath,
                                                        std::string_view formatName);

} // namespace GameEngine::Audio
