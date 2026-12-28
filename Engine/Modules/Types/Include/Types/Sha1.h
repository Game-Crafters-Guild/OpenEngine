#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace GameEngine::Hashing
{

namespace Sha1Detail
{

inline constexpr std::size_t kDigestBytes = 20u;
inline constexpr std::size_t kBlockBytes = 64u;
inline constexpr std::size_t kScheduleWords = 80u;
inline constexpr std::size_t kStateWords = 5u;
inline constexpr std::size_t kLengthFieldBytes = 8u;
inline constexpr std::uint8_t kPaddingMarker = 0x80u;

constexpr void ProcessSha1Block(const std::array<std::uint8_t, kBlockBytes>& block,
                                std::array<std::uint32_t, kStateWords>& state) noexcept
{
    std::array<std::uint32_t, kScheduleWords> schedule{};
    for (std::size_t wordIndex = 0u; wordIndex < 16u; ++wordIndex)
    {
        schedule[wordIndex] =
            (static_cast<std::uint32_t>(block[4u * wordIndex]) << 24u) |
            (static_cast<std::uint32_t>(block[4u * wordIndex + 1u]) << 16u) |
            (static_cast<std::uint32_t>(block[4u * wordIndex + 2u]) << 8u) |
            static_cast<std::uint32_t>(block[4u * wordIndex + 3u]);
    }
    for (std::size_t wordIndex = 16u; wordIndex < kScheduleWords; ++wordIndex)
    {
        schedule[wordIndex] = std::rotl(
            schedule[wordIndex - 3u] ^ schedule[wordIndex - 8u] ^
                schedule[wordIndex - 14u] ^ schedule[wordIndex - 16u],
            1);
    }

    std::uint32_t stateA = state[0];
    std::uint32_t stateB = state[1];
    std::uint32_t stateC = state[2];
    std::uint32_t stateD = state[3];
    std::uint32_t stateE = state[4];

    for (std::size_t roundIndex = 0u; roundIndex < kScheduleWords; ++roundIndex)
    {
        std::uint32_t roundFunction = 0u;
        std::uint32_t roundConstant = 0u;
        if (roundIndex < 20u)
        {
            roundFunction = (stateB & stateC) | ((~stateB) & stateD);
            roundConstant = 0x5A827999u;
        }
        else if (roundIndex < 40u)
        {
            roundFunction = stateB ^ stateC ^ stateD;
            roundConstant = 0x6ED9EBA1u;
        }
        else if (roundIndex < 60u)
        {
            roundFunction = (stateB & stateC) | (stateB & stateD) | (stateC & stateD);
            roundConstant = 0x8F1BBCDCu;
        }
        else
        {
            roundFunction = stateB ^ stateC ^ stateD;
            roundConstant = 0xCA62C1D6u;
        }

        const std::uint32_t nextWord =
            std::rotl(stateA, 5) + roundFunction + stateE + roundConstant + schedule[roundIndex];
        stateE = stateD;
        stateD = stateC;
        stateC = std::rotl(stateB, 30);
        stateB = stateA;
        stateA = nextWord;
    }

    state[0] += stateA;
    state[1] += stateB;
    state[2] += stateC;
    state[3] += stateD;
    state[4] += stateE;
}

} // namespace Sha1Detail

/// 20-byte RFC 3174 SHA-1 digest.
using Sha1Digest = std::array<std::uint8_t, Sha1Detail::kDigestBytes>;

/// Computes the 20-byte RFC 3174 SHA-1 digest of the raw bytes in `text`.
/// Use it for deterministic identifiers and protocol keys, not for password storage or signatures.
[[nodiscard]] constexpr Sha1Digest ComputeSha1(std::string_view text) noexcept
{
    std::array<std::uint32_t, Sha1Detail::kStateWords> state = {
        0x67452301u,
        0xEFCDAB89u,
        0x98BADCFEu,
        0x10325476u,
        0xC3D2E1F0u,
    };

    std::array<std::uint8_t, Sha1Detail::kBlockBytes> block{};
    const std::size_t fullBlockBytes = text.size() & ~(Sha1Detail::kBlockBytes - 1u);
    for (std::size_t offset = 0u; offset < fullBlockBytes; offset += Sha1Detail::kBlockBytes)
    {
        for (std::size_t byteIndex = 0u; byteIndex < Sha1Detail::kBlockBytes; ++byteIndex)
            block[byteIndex] = static_cast<std::uint8_t>(static_cast<unsigned char>(text[offset + byteIndex]));
        Sha1Detail::ProcessSha1Block(block, state);
    }

    block.fill(0u);
    const std::size_t remainderBytes = text.size() - fullBlockBytes;
    for (std::size_t byteIndex = 0u; byteIndex < remainderBytes; ++byteIndex)
        block[byteIndex] = static_cast<std::uint8_t>(static_cast<unsigned char>(text[fullBlockBytes + byteIndex]));
    block[remainderBytes] = Sha1Detail::kPaddingMarker;

    if (remainderBytes + 1u + Sha1Detail::kLengthFieldBytes > Sha1Detail::kBlockBytes)
    {
        Sha1Detail::ProcessSha1Block(block, state);
        block.fill(0u);
    }

    const std::uint64_t bitLength = static_cast<std::uint64_t>(text.size()) * 8u;
    for (std::size_t byteIndex = 0u; byteIndex < Sha1Detail::kLengthFieldBytes; ++byteIndex)
    {
        block[Sha1Detail::kBlockBytes - 1u - byteIndex] =
            static_cast<std::uint8_t>((bitLength >> (byteIndex * 8u)) & 0xFFu);
    }
    Sha1Detail::ProcessSha1Block(block, state);

    Sha1Digest digest{};
    for (std::size_t wordIndex = 0u; wordIndex < Sha1Detail::kStateWords; ++wordIndex)
    {
        digest[4u * wordIndex] = static_cast<std::uint8_t>((state[wordIndex] >> 24u) & 0xFFu);
        digest[4u * wordIndex + 1u] = static_cast<std::uint8_t>((state[wordIndex] >> 16u) & 0xFFu);
        digest[4u * wordIndex + 2u] = static_cast<std::uint8_t>((state[wordIndex] >> 8u) & 0xFFu);
        digest[4u * wordIndex + 3u] = static_cast<std::uint8_t>(state[wordIndex] & 0xFFu);
    }
    return digest;
}

} // namespace GameEngine::Hashing
