#pragma once

#include "Types/Types.h"

#include <span>
#include <string_view>

namespace GameEngine::BlockCompression
{

/// Bytes of one BC7 block of 4 x 4 texels.
inline constexpr uint32 kBC7BlockBytes = 16;
/// Texels of one BC7 block.
inline constexpr uint32 kBC7BlockTexels = 16;

/// The bc7e search profile. Slow is the texture cook's.
enum class BC7Profile : uint8
{
    Slow
};

/// How one BC7 encode searches and weighs its error: RGB error (not perceptual), with alpha
/// errors multiplied by AlphaWeight.
struct BC7EncodeSettings
{
    BC7Profile Profile = BC7Profile::Slow;
    uint32 AlphaWeight = 1;
};

/// bc7e's build id (the kernel commit and the ISPC version), or "none" without the encoder.
std::string_view BC7EncoderVersion();

/// The instruction set bc7e runs on ("sse4", "avx2", "avx512", "neon", "unknown"), or "none" without
/// the encoder. The sets give different bytes for a small share of blocks.
std::string_view BC7EncoderInstructionSet();

/// Encodes 16 RGBA8 texels a block (R in the lowest byte, row-major) into 16 bytes a block, in order.
/// A block's bytes depend only on its texels, the settings and the instruction set. Asserts without bc7e.
void EncodeBC7Blocks(std::span<const uint32> texels, std::span<uint8> blocks, const BC7EncodeSettings& settings);

/// Decodes one BC7 block (all eight modes) to its 4 x 4 texels as RGBA8, row-major, with no
/// allocation. A block with no mode bit set (byte 0 is 0) decodes to 0 in every channel.
void DecodeBC7Block(std::span<const uint8, kBC7BlockBytes> block, std::span<uint8, kBC7BlockTexels * 4> outRgba8);

/// Clears the p-bit of each mode 6 or 7 endpoint with alpha bits 0 in a block whose source texels
/// (`rgba`, RGBA8) include alpha 0, so the endpoint decodes to alpha 0. `blocks` holds
/// ceil(width / 4) x ceil(height / 4) blocks; another size asserts and changes nothing.
void RepairBC7TransparentEndpoints(const uint8* rgba, uint32 width, uint32 height, std::span<uint8> blocks);

} // namespace GameEngine::BlockCompression
