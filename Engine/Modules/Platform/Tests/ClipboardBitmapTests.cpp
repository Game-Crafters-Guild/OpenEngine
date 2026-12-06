// A bitmap on the Windows clipboard has no BMP file header. WriteBmpFileHeader puts one before it, so the
// Image module's decoder reads it; these tests build the clipboard's bytes themselves and never touch the
// system clipboard.

#include "Clipboard/ClipboardBitmap.h"

#include "Image/Decode.h"
#include "Image/ImageHeader.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <vector>

using namespace GameEngine;

namespace
{
constexpr uint32_t kInfoHeaderBytes = 40;
constexpr uint32_t kV5HeaderBytes = 124;
constexpr uint32_t kUncompressed = 0;
constexpr uint32_t kRunLength8 = 1;
constexpr uint32_t kBitFields = 3;
// The byte offset of the masks in a BITMAPV5HEADER.
constexpr std::size_t kV5MasksOffset = 40;

// A device-independent bitmap as the clipboard holds it, and the fields of its info header.
struct Bitmap
{
    int32_t Width = 0;
    // Negative: the rows are stored top first.
    int32_t Height = 0;
    uint16_t Bits = 24;
    uint32_t Compression = kUncompressed;
    uint32_t HeaderBytes = kInfoHeaderBytes;
    uint32_t ColorsUsed = 0;
    // Red, green, blue and, for a V5 header, alpha.
    std::vector<uint32_t> Masks;
    // The pixel rows, each padded to 4 bytes, in the order the header states.
    std::vector<uint8_t> Rows;
};

void Put16(std::vector<uint8_t>& bytes, std::size_t offset, uint16_t value)
{
    bytes[offset] = static_cast<uint8_t>(value);
    bytes[offset + 1] = static_cast<uint8_t>(value >> 8);
}

void Put32(std::vector<uint8_t>& bytes, std::size_t offset, uint32_t value)
{
    for (std::size_t index = 0; index < 4; ++index)
        bytes[offset + index] = static_cast<uint8_t>(value >> (index * 8));
}

// The room for the BMP file header, then `bitmap` as the clipboard holds it.
std::vector<uint8_t> ClipboardFile(const Bitmap& bitmap)
{
    std::vector<uint8_t> file(Platform::kBmpFileHeaderBytes + bitmap.HeaderBytes, 0);
    const std::size_t header = Platform::kBmpFileHeaderBytes;
    Put32(file, header + 0, bitmap.HeaderBytes);
    Put32(file, header + 4, static_cast<uint32_t>(bitmap.Width));
    Put32(file, header + 8, static_cast<uint32_t>(bitmap.Height));
    Put16(file, header + 12, 1);
    Put16(file, header + 14, bitmap.Bits);
    Put32(file, header + 16, bitmap.Compression);
    Put32(file, header + 32, bitmap.ColorsUsed);
    if (bitmap.HeaderBytes == kV5HeaderBytes)
    {
        for (std::size_t mask = 0; mask < bitmap.Masks.size(); ++mask)
            Put32(file, header + kV5MasksOffset + mask * 4, bitmap.Masks[mask]);
    }
    else
    {
        for (const uint32_t mask : bitmap.Masks)
        {
            file.resize(file.size() + 4);
            Put32(file, file.size() - 4, mask);
        }
    }
    file.insert(file.end(), bitmap.Rows.begin(), bitmap.Rows.end());
    return file;
}

Image::Image8 Decode(const std::vector<uint8_t>& file)
{
    return Image::Decode8(file, "clipboard bitmap", Image::DecodeChannels::Rgba);
}

// The RGBA bytes of the pixel at `x`, `y` of `image`, top row first.
std::vector<uint8_t> Pixel(const Image::Image8& image, uint32_t x, uint32_t y)
{
    const std::size_t first = (static_cast<std::size_t>(y) * image.Width + x) * 4;
    return {image.Pixels.begin() + static_cast<std::ptrdiff_t>(first),
            image.Pixels.begin() + static_cast<std::ptrdiff_t>(first + 4)};
}
} // namespace

TEST(ClipboardBitmapTests, ABottomUpBitmapOf24BitsDecodesTopRowFirst)
{
    // Two rows of two blue, green, red pixels, padded to 8 bytes, the bottom row first.
    Bitmap bitmap{.Width = 2, .Height = 2};
    bitmap.Rows = {0, 0, 255, 0, 255, 0, 0, 0,  // bottom: red, green
                   255, 0, 0, 255, 255, 255, 0, 0};  // top: blue, white
    std::vector<uint8_t> file = ClipboardFile(bitmap);
    ASSERT_TRUE(Platform::WriteBmpFileHeader(file));

    const Image::Image8 image = Decode(file);
    ASSERT_TRUE(image.Valid);
    EXPECT_EQ(image.Width, 2u);
    EXPECT_EQ(image.Height, 2u);
    EXPECT_EQ(Pixel(image, 0, 0), (std::vector<uint8_t>{0, 0, 255, 255}));
    EXPECT_EQ(Pixel(image, 1, 0), (std::vector<uint8_t>{255, 255, 255, 255}));
    EXPECT_EQ(Pixel(image, 0, 1), (std::vector<uint8_t>{255, 0, 0, 255}));
    EXPECT_EQ(Pixel(image, 1, 1), (std::vector<uint8_t>{0, 255, 0, 255}));
}

TEST(ClipboardBitmapTests, A32BitBitmapWithNoAlphaIsOpaqueAndAV5BitmapKeepsItsAlpha)
{
    // A top-down 32-bit bitmap whose fourth bytes are all zero: the copying program wrote no alpha.
    Bitmap plain{.Width = 1, .Height = -2, .Bits = 32};
    plain.Rows = {10, 20, 30, 0, 40, 50, 60, 0};
    std::vector<uint8_t> plainFile = ClipboardFile(plain);
    ASSERT_TRUE(Platform::WriteBmpFileHeader(plainFile));
    EXPECT_EQ(Image::ReadImageHeader(std::span<const uint8_t>(plainFile)).Height, 2u)
        << "a header reader sees the extent of a bitmap stored top first";
    const Image::Image8 opaque = Decode(plainFile);
    ASSERT_TRUE(opaque.Valid);
    EXPECT_EQ(Pixel(opaque, 0, 0), (std::vector<uint8_t>{30, 20, 10, 255})) << "the top row is the first stored";
    EXPECT_EQ(Pixel(opaque, 0, 1), (std::vector<uint8_t>{60, 50, 40, 255}));

    // A V5 header with bit-field masks and an alpha mask, as a program that copies transparency writes it.
    Bitmap layered{.Width = 1, .Height = -1, .Bits = 32, .Compression = kBitFields, .HeaderBytes = kV5HeaderBytes};
    layered.Masks = {0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u};
    layered.Rows = {30, 20, 10, 128};
    std::vector<uint8_t> layeredFile = ClipboardFile(layered);
    ASSERT_TRUE(Platform::WriteBmpFileHeader(layeredFile));
    const Image::Image8 translucent = Decode(layeredFile);
    ASSERT_TRUE(translucent.Valid);
    EXPECT_EQ(Pixel(translucent, 0, 0), (std::vector<uint8_t>{10, 20, 30, 128}));
}

TEST(ClipboardBitmapTests, TheMasksAfterAnInfoHeaderComeBeforeThePixels)
{
    Bitmap bitmap{.Width = 1, .Height = 1, .Bits = 32, .Compression = kBitFields};
    bitmap.Masks = {0x00FF0000u, 0x0000FF00u, 0x000000FFu};
    bitmap.Rows = {1, 2, 3, 0};
    std::vector<uint8_t> file = ClipboardFile(bitmap);
    ASSERT_TRUE(Platform::WriteBmpFileHeader(file));
    const Image::Image8 image = Decode(file);
    ASSERT_TRUE(image.Valid);
    EXPECT_EQ(Pixel(image, 0, 0), (std::vector<uint8_t>{3, 2, 1, 255}));
}

TEST(ClipboardBitmapTests, ABitmapThatItsDataDoesNotHoldIsRefusedAndLeftAsItIs)
{
    Bitmap shortRows{.Width = 4, .Height = 4};
    shortRows.Rows = std::vector<uint8_t>(12 * 3, 0);
    std::vector<uint8_t> file = ClipboardFile(shortRows);
    const std::vector<uint8_t> before = file;
    EXPECT_FALSE(Platform::WriteBmpFileHeader(file)) << "three of four rows";
    EXPECT_EQ(file, before);

    // A full color table that the data ends inside, stored top first: the rows would start past the end.
    Bitmap tableCut{.Width = 1, .Height = -1, .Bits = 8, .ColorsUsed = 256};
    tableCut.Rows = std::vector<uint8_t>(8, 0);
    std::vector<uint8_t> tableCutFile = ClipboardFile(tableCut);
    const std::vector<uint8_t> tableCutBefore = tableCutFile;
    EXPECT_FALSE(Platform::WriteBmpFileHeader(tableCutFile)) << "a color table past the end of the data";
    EXPECT_EQ(tableCutFile, tableCutBefore);

    Bitmap compressed{.Width = 1, .Height = 1, .Bits = 8, .Compression = kRunLength8};
    compressed.Rows = std::vector<uint8_t>(256 * 4 + 4, 0);
    std::vector<uint8_t> compressedFile = ClipboardFile(compressed);
    EXPECT_FALSE(Platform::WriteBmpFileHeader(compressedFile)) << "run-length pixels";

    Bitmap palette{.Width = 1, .Height = 1, .Bits = 1, .ColorsUsed = 3};
    palette.Rows = std::vector<uint8_t>(3 * 4 + 4, 0);
    std::vector<uint8_t> paletteFile = ClipboardFile(palette);
    EXPECT_FALSE(Platform::WriteBmpFileHeader(paletteFile)) << "three colors for one bit a pixel";

    Bitmap unknownHeader{.Width = 1, .Height = 1, .HeaderBytes = 64};
    unknownHeader.Rows = std::vector<uint8_t>(4, 0);
    std::vector<uint8_t> unknownFile = ClipboardFile(unknownHeader);
    EXPECT_FALSE(Platform::WriteBmpFileHeader(unknownFile)) << "an info header of a size the decoder does not read";

    std::vector<uint8_t> cut(Platform::kBmpFileHeaderBytes + kInfoHeaderBytes - 1, 0);
    EXPECT_FALSE(Platform::WriteBmpFileHeader(cut)) << "a cut info header";
}
