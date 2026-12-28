#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <span>

namespace GameEngine::Image
{

/// An image file's extent, channels and bits a sample, read from its header without decoding.
struct ImageHeader
{
    uint32_t Width = 0;
    uint32_t Height = 0;
    /// The file's own channels, as DecodeChannels::FromFile decodes them: 1 gray,
    /// 2 gray and alpha, 3 RGB, 4 RGBA. A palette PNG the decoder cannot read the
    /// rest of reports 3.
    uint32_t Channels = 0;
    /// The bits a sample of the file's own data: 8, 16 or 32. A 16-bit PNG, PSD or PNM
    /// reports 16. A Radiance HDR file, the one float format, reports 32. A palette PNG
    /// and a PNG of 1, 2 or 4 bits report 8, the depth they decode to. 0 when not Valid.
    uint32_t BitsPerSample = 0;
    /// False when the file cannot be opened or its header is not one the decodes read; the pixel data
    /// is not read, so a decode can still refuse a Valid file. A PNG is judged by its IHDR: one that
    /// declares more than the decoder reads is Valid, with its declared extent and WithinDecoderLimits false.
    bool Valid = false;
    /// False when the header declares more than stb_image's decoder reads, so every
    /// decode refuses the file by name. For a PNG: a side past 2^24 pixels, more than
    /// 2^30 samples (width * height * channels, a palette counted as 4), or image rows
    /// of more than 2^31 - 1 bytes (a 16-bit grayscale PNG holds at most 32768 x 32766).
    bool WithinDecoderLimits = false;
};

/// The image file formats that ReadImageFileFormat tells by their signature.
enum class ImageFileFormat : uint8_t
{
    /// None of the formats below: another image format, or not an image.
    Other,
    Png,
    Jpeg,
    Gif,
    Webp,
    Dds,
};

/// The most file bytes ReadImageHeader and the decodes in Image/Decode.h accept; the decoder takes its input length as an int.
inline constexpr size_t kMaxDecodeInputBytes = static_cast<size_t>(std::numeric_limits<int>::max());

/// The format of the file that starts with `leadingBytes`, told by its signature alone: the
/// first 12 bytes are enough. It reads no header, so ReadImageHeader can still refuse the file.
ImageFileFormat ReadImageFileFormat(std::span<const uint8_t> leadingBytes);

/// Reads the header of the image file at `file` (any format the decodes in
/// Image/Decode.h read). It reads the file only as far as the header (for a PNG, up
/// to the first image data chunk), so a listing can call it for every image it shows.
/// Allocates no pixels and applies no budget. Thread-safe.
ImageHeader ReadImageHeader(const std::filesystem::path& file);

/// Reads the header from `fileBytes`, a whole image file in memory, as the path overload reads
/// it; allocates no pixels and is thread-safe. Bytes that are empty, larger than a decode reads,
/// cut before the header's extent or not an image give a header that is not Valid.
ImageHeader ReadImageHeader(std::span<const uint8_t> fileBytes);

} // namespace GameEngine::Image
