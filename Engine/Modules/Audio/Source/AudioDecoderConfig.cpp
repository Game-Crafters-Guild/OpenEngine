#include "Audio/AudioDecoderConfig.h"

#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <miniaudio_libvorbis.h>

namespace GameEngine::Audio
{

ma_decoder_config MakeDecoderConfig()
{
    // libvorbis, not miniaudio's stb_vorbis backend: stb_vorbis corrupts the heap on some
    // malformed comment headers, and an .ogg in a project is decoded at import.
    static ma_decoding_backend_vtable* backends[] = {ma_decoding_backend_libvorbis};

    ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, /*channels*/ 0, /*sampleRate*/ 0);
    cfg.ppCustomBackendVTables = backends;
    cfg.customBackendCount = static_cast<ma_uint32>(sizeof(backends) / sizeof(backends[0]));
    return cfg;
}

std::string_view FindUnsupportedAudioExtensionFormat(std::string_view extension)
{
    if (EqualsIgnoreCase(extension, ".aac"))
        return "AAC";
    if (EqualsIgnoreCase(extension, ".m4a"))
        return "M4A";
    return {};
}

std::string FormatUnsupportedAudioMessage(std::string_view assetName,
                                          const std::filesystem::path& assetPath,
                                          std::string_view formatName)
{
    const std::string displayName =
        assetName.empty() ? PathToUtf8(assetPath.stem()) : std::string(assetName);
    std::string message = "Audio '";
    message += displayName;
    message += "' is ";
    message += formatName;
    message += ", which the engine does not decode; re-encode it as Ogg Vorbis, FLAC, MP3 or WAV";
    return message;
}

} // namespace GameEngine::Audio
