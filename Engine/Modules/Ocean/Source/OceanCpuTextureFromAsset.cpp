#include "Ocean/OceanCpuTexture.h"

#include "Assets/TextureAsset.h"
#include "Assets/TextureCook.h"
#include "Mathematics/HalfFloat.h"
#include "Types/Color.h"

#include <utility>

namespace GameEngine::Ocean
{

namespace
{
// One channel of one texel of `pixels`; 1 for a channel that the texture does not have.
float32 ReadChannel(const uint8* pixels, size_t texel, uint32 channels, uint32 channel, uint32 bytesPerChannel)
{
    if (channel >= channels)
        return 1.0f;
    const size_t index = texel * channels + channel;
    if (bytesPerChannel == 1u)
        return static_cast<float32>(pixels[index]) / 255.0f;
    if (bytesPerChannel == 2u)
        return Mathematics::HalfToFloat(reinterpret_cast<const uint16*>(pixels)[index]);
    return reinterpret_cast<const float32*>(pixels)[index];
}

// The base level of a texture as texels: the texture's own bytes, or the decoded copy of a block-compressed level.
struct BaseLevel
{
    const uint8* Texels = nullptr;
    uint64 Bytes = 0;
    uint32 Channels = 0;
    std::vector<uint8> DecodedBytes;
    std::vector<float32> DecodedFloats;
};

// Texels is null when the texture holds no bytes, or blocks that this build cannot decode.
BaseLevel ReadBaseLevel(const TextureAsset& texture)
{
    BaseLevel level;
    const std::vector<TextureMipDesc>& chain = texture.GetMipChain();
    level.Bytes = chain.empty() ? texture.GetDataSize() : chain.front().Size;
    level.Channels = texture.GetChannels();
    level.Texels = texture.GetPixelData();
    if (!level.Texels)
        return level;
    if (!chain.empty())
        level.Texels += chain.front().Offset;
    if (!texture.IsBlockCompressed())
        return level;

    const uint8* blocks = std::exchange(level.Texels, nullptr);
    const size_t blockBytes = static_cast<size_t>(level.Bytes);
    const TextureFormat format = texture.GetFormat();
    level.Channels = 4u;
    if (DecodeBlockPayloadRGBA8(format, texture.GetWidth(), texture.GetHeight(), blocks, blockBytes,
                                level.DecodedBytes))
    {
        level.Texels = level.DecodedBytes.data();
        level.Bytes = level.DecodedBytes.size();
    }
    else if (DecodeBlockPayloadRGBA32F(format, texture.GetWidth(), texture.GetHeight(), blocks, blockBytes,
                                       level.DecodedFloats))
    {
        level.Texels = reinterpret_cast<const uint8*>(level.DecodedFloats.data());
        level.Bytes = level.DecodedFloats.size() * sizeof(float32);
    }
    return level;
}
} // namespace

OceanCpuTextureRG MakeOceanCpuTextureRG(const TextureAsset& texture)
{
    OceanCpuTextureRG out{};
    const BaseLevel level = ReadBaseLevel(texture);
    const size_t texelCount = static_cast<size_t>(texture.GetWidth()) * texture.GetHeight();
    const uint64 minBytes = static_cast<uint64>(texelCount) * level.Channels;
    if (!level.Texels || minBytes == 0u || level.Bytes < minBytes)
        return out;
    const uint64 bytesPerChannel = level.Bytes / minBytes;
    if (bytesPerChannel != 1u && bytesPerChannel != 2u && bytesPerChannel != 4u)
        return out;

    out.Width = texture.GetWidth();
    out.Height = texture.GetHeight();
    out.RG.resize(texelCount * 2u);
    // A GPU sampler gives 0 for the green of BC4. The decoder repeats the red there.
    const bool hasNoGreen = texture.GetFormat() == TextureFormat::BC4;
    const bool decodeSrgb = texture.GetColorSpace() == TextureColorSpace::SRGB && bytesPerChannel == 1u;
    for (size_t texel = 0u; texel < texelCount; ++texel)
    {
        const float32 red = ReadChannel(level.Texels, texel, level.Channels, 0u, static_cast<uint32>(bytesPerChannel));
        const float32 green =
            hasNoGreen ? 0.0f
                       : ReadChannel(level.Texels, texel, level.Channels, 1u, static_cast<uint32>(bytesPerChannel));
        const ColorLinear linear =
            decodeSrgb ? ColorSRGB(red, green, 0.0f, 1.0f).ToLinear() : ColorLinear(red, green, 0.0f, 1.0f);
        out.RG[texel * 2u] = linear.r;
        out.RG[texel * 2u + 1u] = linear.g;
    }
    return out;
}

} // namespace GameEngine::Ocean
