#include "ClipboardBitmap.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>

namespace GameEngine::Platform
{
namespace
{
// The fields of the bitmap's info header (BITMAPINFOHEADER) that size its data, by byte offset.
constexpr std::size_t kHeaderSizeOffset = 0;
constexpr std::size_t kWidthOffset = 4;
constexpr std::size_t kHeightOffset = 8;
constexpr std::size_t kPlanesOffset = 12;
constexpr std::size_t kBitCountOffset = 14;
constexpr std::size_t kCompressionOffset = 16;
constexpr std::size_t kColorsUsedOffset = 32;
// The fields of the BMP file header (BITMAPFILEHEADER), by byte offset.
constexpr std::size_t kFileSizeOffset = 2;
constexpr std::size_t kReservedOffset = 6;
constexpr std::size_t kPixelOffsetOffset = 10;

// The info header sizes the decoder reads: BITMAPINFOHEADER, BITMAPV4HEADER and BITMAPV5HEADER.
constexpr uint32_t kInfoHeaderBytes = 40;
constexpr uint32_t kV4HeaderBytes = 108;
constexpr uint32_t kV5HeaderBytes = 124;
// The two forms of pixel data that are not compressed: BI_RGB and BI_BITFIELDS.
constexpr uint32_t kUncompressed = 0;
constexpr uint32_t kBitFields = 3;
// The red, green and blue masks that follow a BITMAPINFOHEADER of bit-field pixels.
constexpr uint64_t kBitFieldMaskBytes = 12;
constexpr uint64_t kColorEntryBytes = 4;
// A bitmap of at most this many bits a pixel indexes a color table.
constexpr uint32_t kMaxPaletteBits = 8;
// Each pixel row starts on a boundary of 32 bits.
constexpr uint64_t kRowAlignmentBits = 32;
constexpr uint64_t kBitsPerByte = 8;

uint16_t ReadU16(std::span<const uint8_t> bytes, std::size_t offset)
{
    return static_cast<uint16_t>(bytes[offset] | bytes[offset + 1] << 8);
}

uint32_t ReadU32(std::span<const uint8_t> bytes, std::size_t offset)
{
    return uint32_t{bytes[offset]} | uint32_t{bytes[offset + 1]} << 8 | uint32_t{bytes[offset + 2]} << 16 |
           uint32_t{bytes[offset + 3]} << 24;
}

void WriteU32(std::span<uint8_t> bytes, std::size_t offset, uint32_t value)
{
    for (std::size_t index = 0; index < sizeof(value); ++index)
        bytes[offset + index] = static_cast<uint8_t>(value >> (index * kBitsPerByte));
}

bool IsReadBitCount(uint32_t bits)
{
    return bits == 1 || bits == 4 || bits == 8 || bits == 16 || bits == 24 || bits == 32;
}

// The bytes from the start of `dib` to its pixel rows: the info header, the masks and the color table.
// Empty when the header is not one that the decoder reads.
std::optional<uint64_t> PixelRowsStart(std::span<const uint8_t> dib)
{
    if (dib.size() < kInfoHeaderBytes)
        return std::nullopt;
    const uint32_t headerBytes = ReadU32(dib, kHeaderSizeOffset);
    if (headerBytes != kInfoHeaderBytes && headerBytes != kV4HeaderBytes && headerBytes != kV5HeaderBytes)
        return std::nullopt;
    if (headerBytes > dib.size() || ReadU16(dib, kPlanesOffset) != 1)
        return std::nullopt;
    const uint32_t bits = ReadU16(dib, kBitCountOffset);
    const uint32_t compression = ReadU32(dib, kCompressionOffset);
    const bool bitFields = compression == kBitFields;
    if (!IsReadBitCount(bits) || (compression != kUncompressed && !bitFields) || (bitFields && bits != 16 && bits != 32))
        return std::nullopt;

    uint64_t colors = ReadU32(dib, kColorsUsedOffset);
    if (bits <= kMaxPaletteBits)
    {
        const uint64_t paletteColors = uint64_t{1} << bits;
        colors = colors == 0 ? paletteColors : colors;
        if (colors > paletteColors)
            return std::nullopt;
    }
    const uint64_t masks = bitFields && headerBytes == kInfoHeaderBytes ? kBitFieldMaskBytes : 0;
    return uint64_t{headerBytes} + masks + colors * kColorEntryBytes;
}

// The pixel rows that the header of `dib` declares from `pixelOffset` on; empty when `dib` does not hold them all.
std::optional<ClipboardBitmap> RowsOf(std::span<const uint8_t> dib, uint64_t pixelOffset)
{
    const auto width = static_cast<int32_t>(ReadU32(dib, kWidthOffset));
    const auto height = static_cast<int32_t>(ReadU32(dib, kHeightOffset));
    if (width <= 0 || height == 0 || height == std::numeric_limits<int32_t>::min() || pixelOffset > dib.size())
        return std::nullopt;
    const uint64_t rowBits = static_cast<uint64_t>(width) * ReadU16(dib, kBitCountOffset);
    ClipboardBitmap rows;
    rows.PixelOffset = pixelOffset;
    rows.RowBytes = (rowBits + kRowAlignmentBits - 1) / kRowAlignmentBits * (kRowAlignmentBits / kBitsPerByte);
    rows.TopFirst = height < 0;
    rows.Rows = rows.TopFirst ? static_cast<uint64_t>(-static_cast<int64_t>(height)) : static_cast<uint64_t>(height);
    if (rows.Rows > (dib.size() - pixelOffset) / rows.RowBytes)
        return std::nullopt;
    return rows;
}

// Stores the rows of `dib` bottom first, with a positive height: a header reader reports a negative height
// as a huge extent (stb_image's info call does), so the decode would refuse the bitmap.
void StoreBottomFirst(std::span<uint8_t> dib, const ClipboardBitmap& rows)
{
    const std::span<uint8_t> pixels = dib.subspan(rows.PixelOffset, rows.RowBytes * rows.Rows);
    for (uint64_t top = 0, bottom = rows.Rows - 1; top < bottom; ++top, --bottom)
        std::swap_ranges(pixels.begin() + static_cast<std::ptrdiff_t>(top * rows.RowBytes),
                         pixels.begin() + static_cast<std::ptrdiff_t>((top + 1) * rows.RowBytes),
                         pixels.begin() + static_cast<std::ptrdiff_t>(bottom * rows.RowBytes));
    WriteU32(dib, kHeightOffset, static_cast<uint32_t>(rows.Rows));
}
} // namespace

std::optional<ClipboardBitmap> ClipboardBitmap::Read(std::span<const uint8_t> dib)
{
    const std::optional<uint64_t> pixelOffset = PixelRowsStart(dib);
    return pixelOffset ? RowsOf(dib, *pixelOffset) : std::nullopt;
}

bool WriteBmpFileHeader(std::span<uint8_t> file)
{
    if (file.size() <= kBmpFileHeaderBytes || file.size() > std::numeric_limits<uint32_t>::max())
        return false;
    const std::span<uint8_t> dib = file.subspan(kBmpFileHeaderBytes);
    const std::optional<ClipboardBitmap> bitmap = ClipboardBitmap::Read(dib);
    if (!bitmap)
        return false;
    if (bitmap->TopFirst)
        StoreBottomFirst(dib, *bitmap);
    file[0] = 'B';
    file[1] = 'M';
    WriteU32(file, kFileSizeOffset, static_cast<uint32_t>(file.size()));
    WriteU32(file, kReservedOffset, 0);
    WriteU32(file, kPixelOffsetOffset, static_cast<uint32_t>(kBmpFileHeaderBytes + bitmap->PixelOffset));
    return true;
}

} // namespace GameEngine::Platform
