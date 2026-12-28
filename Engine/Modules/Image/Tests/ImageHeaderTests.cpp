#include "Image/ImageHeader.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{
std::filesystem::path WriteTempFile(const std::string& name, const std::string& contents)
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() / name;
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << contents;
    return path;
}

std::string BigEndian32(uint32_t value)
{
    return {static_cast<char>(value >> 24), static_cast<char>(value >> 16), static_cast<char>(value >> 8),
            static_cast<char>(value)};
}

// The signature and IHDR of a PNG (deflate, no filter, no interlace), then an empty IDAT:
// the header alone. Color type 0 is gray, 2 RGB, 3 a palette.
std::string PngHeader(uint32_t width, uint32_t height, uint8_t bitDepth, uint8_t colorType)
{
    std::string png("\x89PNG\r\n\x1a\n", 8);
    png += BigEndian32(13) + "IHDR" + BigEndian32(width) + BigEndian32(height);
    png += std::string{static_cast<char>(bitDepth), static_cast<char>(colorType), '\0', '\0', '\0'};
    png += BigEndian32(0) + BigEndian32(0) + "IDAT" + BigEndian32(0);
    return png;
}

uint32_t ReadBitsPerSample(const std::string& name, const std::string& contents)
{
    const std::filesystem::path path = WriteTempFile(name, contents);
    const uint32_t bits = Image::ReadImageHeader(path).BitsPerSample;
    std::filesystem::remove(path);
    return bits;
}

std::span<const uint8_t> AsBytes(const std::string& contents)
{
    return {reinterpret_cast<const uint8_t*>(contents.data()), contents.size()};
}

// A minimal header of each format the bytes tests read, and the magic that starts it.
struct HeaderFixture
{
    const char* Name;
    std::string Contents;
    std::string Magic;
};

std::vector<HeaderFixture> HeaderFixtures()
{
    const std::string pngSignature("\x89PNG\r\n\x1a\n", 8);
    return {
        {"ge-image-header-bytes-gray16.png", PngHeader(4, 2, 16, 0), pngSignature},
        {"ge-image-header-bytes-rgb8.png", PngHeader(4, 2, 8, 2), pngSignature},
        {"ge-image-header-bytes-palette.png", PngHeader(4, 2, 8, 3), pngSignature},
        {"ge-image-header-bytes-past.png", PngHeader(40000, 40000, 16, 0), pngSignature},
        {"ge-image-header-bytes-gray8.pgm", "P5\n3 2\n255\n", "P5\n"},
        {"ge-image-header-bytes-gray16.pgm", "P5\n3 2\n65535\n", "P5\n"},
        {"ge-image-header-bytes-float.hdr", "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 2 +X 3\n", "#?RADIANCE\n"},
    };
}
} // namespace

// The header gives the extent and the file's own channels; the declared pixels are
// never read (the file holds none).
TEST(ImageHeader, ReadsTheExtentAndChannelsFromTheHeaderAlone)
{
    const std::filesystem::path pgm = WriteTempFile("ge-image-header-gray.pgm", "P5\n3000 2000\n255\n");
    const Image::ImageHeader header = Image::ReadImageHeader(pgm);
    EXPECT_TRUE(header.Valid);
    EXPECT_EQ(header.Width, 3000u);
    EXPECT_EQ(header.Height, 2000u);
    EXPECT_EQ(header.Channels, 1u);
    EXPECT_TRUE(header.WithinDecoderLimits);
    std::filesystem::remove(pgm);

    const std::filesystem::path text = WriteTempFile("ge-image-header-text.png", "not an image");
    EXPECT_FALSE(Image::ReadImageHeader(text).Valid);
    std::filesystem::remove(text);
    EXPECT_FALSE(Image::ReadImageHeader(std::filesystem::temp_directory_path() / "ge-image-header-missing.png").Valid);
}

// A 16-bit grayscale PNG's image rows must fit in 2^31 - 1 bytes: 32768 x 32766 is within
// what the decoder reads, 32768 x 32767 is past it. Both report their declared extent.
TEST(ImageHeader, ReportsWhetherAPngIsWithinWhatTheDecoderReads)
{
    const std::filesystem::path fits = WriteTempFile("ge-image-header-32766.png", PngHeader(32768, 32766, 16, 0));
    const Image::ImageHeader within = Image::ReadImageHeader(fits);
    EXPECT_TRUE(within.Valid);
    EXPECT_TRUE(within.WithinDecoderLimits);
    EXPECT_EQ(within.Width, 32768u);
    EXPECT_EQ(within.Height, 32766u);
    std::filesystem::remove(fits);

    const std::filesystem::path past = WriteTempFile("ge-image-header-32767.png", PngHeader(32768, 32767, 16, 0));
    const Image::ImageHeader beyond = Image::ReadImageHeader(past);
    EXPECT_TRUE(beyond.Valid);
    EXPECT_FALSE(beyond.WithinDecoderLimits);
    EXPECT_EQ(beyond.Width, 32768u);
    EXPECT_EQ(beyond.Height, 32767u);
    std::filesystem::remove(past);

    // Past stb_image's header limit (2^30 samples): still the declared extent.
    const std::filesystem::path huge = WriteTempFile("ge-image-header-huge.png", PngHeader(40000, 40000, 16, 0));
    const Image::ImageHeader declared = Image::ReadImageHeader(huge);
    EXPECT_TRUE(declared.Valid);
    EXPECT_FALSE(declared.WithinDecoderLimits);
    EXPECT_EQ(declared.Width, 40000u);
    std::filesystem::remove(huge);
}

// A PNG reports the depth its IHDR declares, also past what the decoder reads. A palette
// and a depth below 8 bits decode to 8 bits a sample.
TEST(ImageHeader, ReportsThePngBitsASampleFromItsIhdr)
{
    EXPECT_EQ(ReadBitsPerSample("ge-image-header-gray8.png", PngHeader(4, 2, 8, 0)), 8u);
    EXPECT_EQ(ReadBitsPerSample("ge-image-header-gray16.png", PngHeader(4, 2, 16, 0)), 16u);
    EXPECT_EQ(ReadBitsPerSample("ge-image-header-rgb16.png", PngHeader(4, 2, 16, 2)), 16u);
    EXPECT_EQ(ReadBitsPerSample("ge-image-header-palette.png", PngHeader(4, 2, 8, 3)), 8u);
    EXPECT_EQ(ReadBitsPerSample("ge-image-header-gray1.png", PngHeader(4, 2, 1, 0)), 8u);
    EXPECT_EQ(ReadBitsPerSample("ge-image-header-huge16.png", PngHeader(40000, 40000, 16, 0)), 16u);
}

// The other containers: an 8-bit and a 16-bit PGM, and a Radiance HDR file, which holds
// floats. A file that is not an image reports 0.
TEST(ImageHeader, ReportsTheBitsASampleOfOtherFormats)
{
    EXPECT_EQ(ReadBitsPerSample("ge-image-header-gray8.pgm", "P5\n3 2\n255\n"), 8u);
    EXPECT_EQ(ReadBitsPerSample("ge-image-header-gray16.pgm", "P5\n3 2\n65535\n"), 16u);
    EXPECT_EQ(ReadBitsPerSample("ge-image-header-float.hdr", "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 2 +X 3\n"), 32u);
    EXPECT_EQ(ReadBitsPerSample("ge-image-header-text.txt", "not an image"), 0u);
}

// A file's bytes in memory give the header that the file on disk gives, for each format
// and also for a PNG past what the decoder reads.
TEST(ImageHeader, ReadsTheSameHeaderFromBytesAsFromTheFile)
{
    for (const HeaderFixture& fixture : HeaderFixtures())
    {
        const std::filesystem::path path = WriteTempFile(fixture.Name, fixture.Contents);
        const Image::ImageHeader fromFile = Image::ReadImageHeader(path);
        std::filesystem::remove(path);
        const Image::ImageHeader fromBytes = Image::ReadImageHeader(AsBytes(fixture.Contents));
        EXPECT_TRUE(fromBytes.Valid) << fixture.Name;
        EXPECT_EQ(fromBytes.Valid, fromFile.Valid) << fixture.Name;
        EXPECT_EQ(fromBytes.Width, fromFile.Width) << fixture.Name;
        EXPECT_EQ(fromBytes.Height, fromFile.Height) << fixture.Name;
        EXPECT_EQ(fromBytes.Channels, fromFile.Channels) << fixture.Name;
        EXPECT_EQ(fromBytes.BitsPerSample, fromFile.BitsPerSample) << fixture.Name;
        EXPECT_EQ(fromBytes.WithinDecoderLimits, fromFile.WithinDecoderLimits) << fixture.Name;
    }
}

// Bytes that stop before the header's extent, and no bytes at all, are not an image.
TEST(ImageHeader, RefusesBytesThatEndBeforeTheHeader)
{
    EXPECT_FALSE(Image::ReadImageHeader(std::span<const uint8_t>()).Valid);
    for (const HeaderFixture& fixture : HeaderFixtures())
    {
        const Image::ImageHeader header = Image::ReadImageHeader(AsBytes(fixture.Magic));
        EXPECT_FALSE(header.Valid) << fixture.Name;
        EXPECT_EQ(header.Width, 0u) << fixture.Name;
        EXPECT_EQ(header.BitsPerSample, 0u) << fixture.Name;
    }
}

// The format comes from the signature alone: a PNG, a JPEG or either GIF version, even when
// no header follows it. Another image format, text, a cut signature and no bytes are Other.
TEST(ImageHeader, TellsAPngAJpegAndAGifByTheirSignature)
{
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes(PngHeader(4, 2, 8, 2))), Image::ImageFileFormat::Png);
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes(std::string("\x89PNG\r\n\x1a\n", 8))), Image::ImageFileFormat::Png);
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes(std::string("\xff\xd8\xff\xe0", 4))), Image::ImageFileFormat::Jpeg);
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes("GIF87a")), Image::ImageFileFormat::Gif);
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes("GIF89a")), Image::ImageFileFormat::Gif);

    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes("P5\n3 2\n255\n")), Image::ImageFileFormat::Other);
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes("GIF88a")), Image::ImageFileFormat::Other);
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes(std::string("\x89PNG\r\n\x1a", 7))), Image::ImageFileFormat::Other);
    EXPECT_EQ(Image::ReadImageFileFormat(std::span<const uint8_t>()), Image::ImageFileFormat::Other);
}

// A WebP RIFF container is recognized by its 12-byte signature; other RIFF containers and cut
// signatures report Other.
TEST(ImageHeader, TellsAWebpByItsRiffSignature)
{
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes(std::string("RIFF\x10\x00\x00\x00WEBP", 12))),
              Image::ImageFileFormat::Webp);
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes(std::string("RIFF\x10\x00\x00\x00WEBPVP8 \x00\x00\x00\x00", 20))),
              Image::ImageFileFormat::Webp);

    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes(std::string("RIFF\x10\x00\x00\x00WAVE", 12))),
              Image::ImageFileFormat::Other);
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes(std::string("RIFF\x10\x00\x00\x00WEB", 11))),
              Image::ImageFileFormat::Other);
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes(std::string("RIFX\x10\x00\x00\x00WEBP", 12))),
              Image::ImageFileFormat::Other);
}

// A DDS container is recognized by its 4-byte "DDS " signature; truncated or mismatched
// signatures report Other.
TEST(ImageHeader, TellsADdsByItsSignature)
{
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes("DDS ")), Image::ImageFileFormat::Dds);
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes(std::string("DDS \x7c\x00\x00\x00", 8))),
              Image::ImageFileFormat::Dds);

    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes("DDS")), Image::ImageFileFormat::Other);
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes(std::string("DDS\x00", 4))), Image::ImageFileFormat::Other);
    EXPECT_EQ(Image::ReadImageFileFormat(AsBytes("dds ")), Image::ImageFileFormat::Other);
}

// A header whose signature is not its format's is not an image.
TEST(ImageHeader, RefusesBytesWithAWrongSignature)
{
    for (const HeaderFixture& fixture : HeaderFixtures())
    {
        std::string contents = fixture.Contents;
        contents[0] = static_cast<char>(contents[0] ^ 0x01);
        EXPECT_FALSE(Image::ReadImageHeader(AsBytes(contents)).Valid) << fixture.Name;
    }
}
