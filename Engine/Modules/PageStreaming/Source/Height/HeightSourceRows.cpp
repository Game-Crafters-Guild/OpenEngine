#include "HeightSourceRows.h"

#include "FileSystem/SharedFileRead.h"
#include "Image/Decode.h"
#include "Types/PathUtils.h"

#include <cstring>
#include <utility>

namespace GameEngine::PageStreaming
{
namespace
{

// Today's 16-bit decoders' constant (Terrain/Heightfield.cpp): a normalized sample is word * this.
constexpr float32 kInv65535 = 1.0f / 65535.0f;

std::size_t BytesPerSample(HeightSourceFormat format)
{
    return format == HeightSourceFormat::R32 ? sizeof(float32) : sizeof(uint16);
}

} // namespace

std::string HeightSourceRows::Open(const HeightCookSource& source, FileSystem::FileReadQueue* reads)
{
    m_Source = source;
    m_Decoded.clear();
    if (source.Format != HeightSourceFormat::Png16)
    {
        m_Reader = std::make_unique<SourceRangeReader>(source.File, reads);
        return m_Reader->IsOpen() ? std::string{} : "the heightmap " + PathToUtf8(source.File) + " could not be opened";
    }

    ByteBuffer fileBytes;
    if (!ReadFileBytesShared(source.File, fileBytes))
        return "the PNG " + PathToUtf8(source.File) + " could not be read";
    Image::Image16 decoded = Image::Decode16(fileBytes, PathToUtf8(source.File), Image::DecodeChannels::Gray);
    if (!decoded.Valid)
        return "the PNG " + PathToUtf8(source.File) + " could not be decoded";
    if (decoded.Width != source.SamplesX || decoded.Height != source.SamplesZ)
        return "the PNG " + PathToUtf8(source.File) + " changed size since it was resolved; cook it again";
    m_Decoded = std::move(decoded.Pixels);
    return {};
}

void HeightSourceRows::RequestRows(uint32 firstRow, uint32 rowCount)
{
    m_FirstRow = firstRow;
    m_RowCount = rowCount;
    if (!m_Reader)
        return;
    const uint64 rowBytes = static_cast<uint64>(m_Source.SamplesX) * BytesPerSample(m_Source.Format);
    m_Reader->Request(rowBytes * firstRow, rowBytes * rowCount);
}

std::string HeightSourceRows::ReadError() const
{
    return m_Reader ? m_Reader->LastError() : std::string{};
}

bool HeightSourceRows::TakeRows(float32* out)
{
    const std::size_t count = static_cast<std::size_t>(m_Source.SamplesX) * m_RowCount;
    if (m_Source.Format == HeightSourceFormat::Png16)
    {
        const std::size_t first = static_cast<std::size_t>(m_Source.SamplesX) * m_FirstRow;
        if (first + count > m_Decoded.size())
            return false;
        for (std::size_t i = 0; i < count; ++i)
            out[i] = static_cast<float32>(m_Decoded[first + i]) * kInv65535;
        return true;
    }

    if (!m_Reader->Take(m_Band) || m_Band.Size() != count * BytesPerSample(m_Source.Format))
        return false;
    if (m_Source.Format == HeightSourceFormat::R32)
    {
        std::memcpy(out, m_Band.Data(), m_Band.Size());
        return true;
    }
    uint16 word = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        std::memcpy(&word, m_Band.Data() + i * sizeof(uint16), sizeof(uint16));
        out[i] = static_cast<float32>(word) * kInv65535;
    }
    return true;
}

} // namespace GameEngine::PageStreaming
