#include "Types/Sha1.h"

#include "Types/FormatNumber.h"

#include <string>
#include <string_view>

#include <gtest/gtest.h>

namespace GameEngine::Hashing::Tests
{
namespace
{

std::string DigestToHex(const Sha1Digest& digest)
{
    std::string hex;
    hex.reserve(digest.size() * 2u);
    AppendHexBytes(hex, digest);
    return hex;
}

} // namespace

TEST(Sha1Tests, EmptyAndNullViewMatchRfc3174)
{
    constexpr std::string_view kExpected = "da39a3ee5e6b4b0d3255bfef95601890afd80709";
    constexpr std::string_view kNullView{};
    static_assert(kNullView.data() == nullptr);
    constexpr Sha1Digest kEmptyDigest = ComputeSha1(kNullView);
    static_assert(kEmptyDigest[0] == 0xDAu && kEmptyDigest[19] == 0x09u);

    EXPECT_EQ(DigestToHex(kEmptyDigest), kExpected);
    EXPECT_EQ(DigestToHex(ComputeSha1("")), kExpected);
}

TEST(Sha1Tests, StandardAndPaddingBoundaryVectorsMatchRfc3174)
{
    EXPECT_EQ(DigestToHex(ComputeSha1("abc")), "a9993e364706816aba3e25717850c26c9cd0d89d");

    // 55 bytes fit inside one padded 64-byte block; 56 and 63 bytes spill into a second tail block.
    EXPECT_EQ(DigestToHex(ComputeSha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnop")),
              "47b172810795699fe739197d1a1f5960700242f1");
    EXPECT_EQ(DigestToHex(ComputeSha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
              "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    EXPECT_EQ(DigestToHex(ComputeSha1(std::string(63u, 'a'))), "03f09f5b158a7a8cdad920bddc29b81c18a551f5");

    // 112 bytes fill one 64-byte input block and place 48 remaining bytes in one padded tail block.
    constexpr std::string_view kTwoBlockVector =
        "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
        "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
    EXPECT_EQ(DigestToHex(ComputeSha1(kTwoBlockVector)), "a49b2446a02c645bf419f995b67091253a04a259");

    // After one full 64-byte input block, 119 bytes (remainder 55) use one tail block and 120 bytes use two.
    EXPECT_EQ(DigestToHex(ComputeSha1(std::string(119u, 'a'))), "ee971065aaa017e0632a8ca6c77bb3bf8b1dfc56");
    EXPECT_EQ(DigestToHex(ComputeSha1(std::string(120u, 'a'))), "f34c1488385346a55709ba056ddd08280dd4c6d6");
}

TEST(Sha1Tests, Exact64ByteBlockAndEmbeddedNullBytesHashAllBytes)
{
    const std::string exactBlock(64u, 'a');
    EXPECT_EQ(DigestToHex(ComputeSha1(exactBlock)), "0098ba824b5c16427bd7a1122a5a442a25ec644d");

    constexpr std::string_view kBinaryBytes("\x61\x00\x62\xFF\x00", 5u);
    EXPECT_EQ(DigestToHex(ComputeSha1(kBinaryBytes)), "d4346a73eb2efd64a6aa89b628a29f1de3a5fa16");
}

TEST(Sha1Tests, DigestOfAbcIsAConstantExpression)
{
    constexpr Sha1Digest kDigest = ComputeSha1("abc");
    static_assert(kDigest[0] == 0xA9u && kDigest[19] == 0x9Du);
    EXPECT_EQ(DigestToHex(kDigest), "a9993e364706816aba3e25717850c26c9cd0d89d");
}

TEST(Sha1Tests, MillionRepeatedBytesMatchFips180Vector)
{
    const std::string millionA(1000000u, 'a');
    EXPECT_EQ(DigestToHex(ComputeSha1(millionA)), "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
}

} // namespace GameEngine::Hashing::Tests
