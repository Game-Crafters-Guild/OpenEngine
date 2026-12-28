#include "Image/ImageHeader.h"

#include "PngDeclaration.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <optional>

#include <stb_image.h>

namespace GameEngine::Image
{
namespace
{
// The signatures that start a PNG, a JPEG (its start-of-image marker and the next marker's
// lead byte), the two GIF versions, a WebP RIFF container and a DDS container.
constexpr std::array<uint8_t, 8> kPngSignature = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
constexpr std::array<uint8_t, 3> kJpegSignature = {0xff, 0xd8, 0xff};
constexpr std::array<uint8_t, 6> kGif87Signature = {'G', 'I', 'F', '8', '7', 'a'};
constexpr std::array<uint8_t, 6> kGif89Signature = {'G', 'I', 'F', '8', '9', 'a'};
constexpr std::array<uint8_t, 4> kRiffSignature = {'R', 'I', 'F', 'F'};
constexpr std::array<uint8_t, 4> kWebpFormType = {'W', 'E', 'B', 'P'};
constexpr size_t kWebpFormTypeOffset = 8;
constexpr std::array<uint8_t, 4> kDdsSignature = {'D', 'D', 'S', ' '};

bool StartsWith(std::span<const uint8_t> bytes, std::span<const uint8_t> signature)
{
    return bytes.size() >= signature.size() && std::equal(signature.begin(), signature.end(), bytes.begin());
}

// stb_image's reader callbacks over a std::ifstream, which opens any filesystem path.
int ReadFromStream(void* user, char* data, int size)
{
    auto* stream = static_cast<std::ifstream*>(user);
    stream->read(data, size);
    return static_cast<int>(stream->gcount());
}

void SkipInStream(void* user, int count)
{
    auto* stream = static_cast<std::ifstream*>(user);
    stream->clear();
    stream->seekg(count, std::ios::cur);
}

int IsStreamAtEnd(void* user)
{
    auto* stream = static_cast<std::ifstream*>(user);
    return stream->peek() == std::ifstream::traits_type::eof() ? 1 : 0;
}

// The bits a sample of the depths the decodes read: the 8-bit formats, 16-bit PNG, PSD and
// PNM, and the float HDR.
constexpr uint32_t kByteSampleBits = 8;
constexpr uint32_t kWordSampleBits = 16;
constexpr uint32_t kFloatSampleBits = 32;

// The stb_image header queries over an open file. Each query reads from the file's start.
class StreamQueries
{
public:
    explicit StreamQueries(std::ifstream& stream)
        : m_Stream(stream)
    {
    }

    bool Info(int& width, int& height, int& channels)
    {
        Rewind();
        return stbi_info_from_callbacks(&m_Callbacks, &m_Stream, &width, &height, &channels) != 0;
    }

    bool IsHdr()
    {
        Rewind();
        return stbi_is_hdr_from_callbacks(&m_Callbacks, &m_Stream) != 0;
    }

    bool Is16Bit()
    {
        Rewind();
        return stbi_is_16_bit_from_callbacks(&m_Callbacks, &m_Stream) != 0;
    }

private:
    void Rewind()
    {
        m_Stream.clear();
        m_Stream.seekg(0);
    }

    std::ifstream& m_Stream;
    stbi_io_callbacks m_Callbacks{ReadFromStream, SkipInStream, IsStreamAtEnd};
};

// The stb_image header queries over file bytes in memory. The caller checks the size
// against kMaxDecodeInputBytes; stb_image reads no byte past that length.
class MemoryQueries
{
public:
    explicit MemoryQueries(std::span<const uint8_t> fileBytes)
        : m_Bytes(fileBytes)
    {
    }

    bool Info(int& width, int& height, int& channels) const
    {
        return stbi_info_from_memory(m_Bytes.data(), Length(), &width, &height, &channels) != 0;
    }

    bool IsHdr() const { return stbi_is_hdr_from_memory(m_Bytes.data(), Length()) != 0; }

    bool Is16Bit() const { return stbi_is_16_bit_from_memory(m_Bytes.data(), Length()) != 0; }

private:
    int Length() const { return static_cast<int>(m_Bytes.size()); }

    std::span<const uint8_t> m_Bytes;
};

// The header from a PNG's declaration, when the file is a PNG, and the stb_image queries.
// Both overloads of ReadImageHeader come here, so a file and its bytes read the same.
template <typename Queries>
ImageHeader ReadHeader(const std::optional<PngDeclaration>& png, Queries& queries)
{
    ImageHeader header{};
    int width = 0;
    int height = 0;
    int channels = 0;
    const bool read = queries.Info(width, height, channels) && width > 0 && height > 0;
    if (png)
    {
        // The IHDR is the declaration, including an extent stb_image refuses to read.
        header.Width = png->Width;
        header.Height = png->Height;
        header.Channels = read ? static_cast<uint32_t>(channels) : png->Channels;
        header.BitsPerSample = png->BitDepth == kWordSampleBits ? kWordSampleBits : kByteSampleBits;
        header.Valid = true;
        header.WithinDecoderLimits = png->WithinDecoderLimits;
        return header;
    }
    if (!read)
        return header;
    header.Width = static_cast<uint32_t>(width);
    header.Height = static_cast<uint32_t>(height);
    header.Channels = static_cast<uint32_t>(channels);
    if (queries.IsHdr())
        header.BitsPerSample = kFloatSampleBits;
    else
        header.BitsPerSample = queries.Is16Bit() ? kWordSampleBits : kByteSampleBits;
    header.Valid = true;
    header.WithinDecoderLimits = true;
    return header;
}
} // namespace

ImageFileFormat ReadImageFileFormat(std::span<const uint8_t> leadingBytes)
{
    if (StartsWith(leadingBytes, kPngSignature))
        return ImageFileFormat::Png;
    if (StartsWith(leadingBytes, kJpegSignature))
        return ImageFileFormat::Jpeg;
    if (StartsWith(leadingBytes, kGif87Signature) || StartsWith(leadingBytes, kGif89Signature))
        return ImageFileFormat::Gif;
    if (StartsWith(leadingBytes, kRiffSignature) && leadingBytes.size() >= kWebpFormTypeOffset &&
        StartsWith(leadingBytes.subspan(kWebpFormTypeOffset), kWebpFormType))
        return ImageFileFormat::Webp;
    if (StartsWith(leadingBytes, kDdsSignature))
        return ImageFileFormat::Dds;
    return ImageFileFormat::Other;
}

ImageHeader ReadImageHeader(const std::filesystem::path& file)
{
    std::ifstream stream(file, std::ios::binary);
    if (!stream)
        return {};
    uint8_t leading[kPngDeclarationBytes] = {};
    stream.read(reinterpret_cast<char*>(leading), sizeof(leading));
    const std::optional<PngDeclaration> png =
        ReadPngDeclaration(std::span<const uint8_t>(leading, static_cast<size_t>(stream.gcount())));
    StreamQueries queries(stream);
    return ReadHeader(png, queries);
}

ImageHeader ReadImageHeader(std::span<const uint8_t> fileBytes)
{
    if (fileBytes.empty() || fileBytes.size() > kMaxDecodeInputBytes)
        return {};
    MemoryQueries queries(fileBytes);
    return ReadHeader(ReadPngDeclaration(fileBytes), queries);
}

} // namespace GameEngine::Image
