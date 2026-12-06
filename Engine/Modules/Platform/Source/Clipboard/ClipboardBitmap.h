#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace GameEngine::Platform
{

/// The size of a BMP file's own header, which a bitmap on the Windows clipboard does not carry.
inline constexpr std::size_t kBmpFileHeaderBytes = 14;

/// Where the pixel rows of a device-independent bitmap (CF_DIB on the Windows clipboard: the info
/// header, its color masks and color table, then the pixel rows) lie, read from its header.
struct ClipboardBitmap
{
    /// The bytes from the start of the bitmap to its first pixel row.
    uint64_t PixelOffset = 0;
    /// The bytes of one pixel row, padded to 4 bytes.
    uint64_t RowBytes = 0;
    uint64_t Rows = 0;
    /// The header's height is negative: the rows are stored top first.
    bool TopFirst = false;

    /// The layout of `dib`; empty when the bitmap is not one that the Image module decodes: its info
    /// header is cut or of a size it does not read, it is compressed, or its masks, color table or
    /// pixel rows need more bytes than `dib` holds.
    static std::optional<ClipboardBitmap> Read(std::span<const uint8_t> dib);
};

/// Makes `file` a BMP file: writes the file header into its first kBmpFileHeaderBytes and stores
/// top-first rows bottom first. False, with `file` unchanged, when ClipboardBitmap::Read refuses the bitmap.
bool WriteBmpFileHeader(std::span<uint8_t> file);

} // namespace GameEngine::Platform
