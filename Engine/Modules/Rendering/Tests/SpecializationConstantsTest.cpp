/**
 * @file SpecializationConstantsTest.cpp
 * @brief Tests of the packed layout that the backends read from SpecializationConstants.
 */

#include <gtest/gtest.h>
#include "Rendering/Core/SpecializationConstants.h"

#include <cstring>

using namespace GameEngine::Rendering;

// The Vulkan and Metal backends build their specialization info from
// GetEntries() and GetDataPtr(): each entry's Offset and Size must address
// its value in the packed data.
TEST(SpecializationConstantsTest, EntriesAddressTheirValuesInPackedData) {
    SpecializationConstants constants;
    EXPECT_TRUE(constants.IsEmpty());
    EXPECT_EQ(constants.GetDataPtr(), nullptr);

    constants.AddConstant(0, 32u);
    constants.AddConstant(1, true);
    constants.AddConstant(2, 1.5f);

    EXPECT_FALSE(constants.IsEmpty());
    ASSERT_EQ(constants.GetEntries().Size(), 3u);
    ASSERT_NE(constants.GetDataPtr(), nullptr);
    EXPECT_EQ(constants.GetDataSize(), sizeof(uint32_t) + sizeof(bool) + sizeof(float));

    for (const auto& [constantId, entry] : constants.GetEntries()) {
        EXPECT_EQ(entry.ConstantId, constantId);
        EXPECT_LE(entry.Offset + entry.Size, constants.GetDataSize());
    }

    const auto* uintEntry = constants.GetEntries().Find(0);
    const auto* boolEntry = constants.GetEntries().Find(1);
    const auto* floatEntry = constants.GetEntries().Find(2);
    ASSERT_NE(uintEntry, nullptr);
    ASSERT_NE(boolEntry, nullptr);
    ASSERT_NE(floatEntry, nullptr);
    const uint8_t* data = constants.GetDataPtr();
    uint32_t uintValue = 0;
    bool boolValue = false;
    float floatValue = 0.0f;
    std::memcpy(&uintValue, data + uintEntry->Offset, uintEntry->Size);
    std::memcpy(&boolValue, data + boolEntry->Offset, boolEntry->Size);
    std::memcpy(&floatValue, data + floatEntry->Offset, floatEntry->Size);
    EXPECT_EQ(uintValue, 32u);
    EXPECT_TRUE(boolValue);
    EXPECT_FLOAT_EQ(floatValue, 1.5f);
}

// GetHash is part of the pipeline desc's content hash, which keys the pipeline
// cache: a fixed set of constants hashes to one value in any insertion order.
TEST(SpecializationConstantsTest, HashOfAFixedSetIsPinned) {
    SpecializationConstants first;
    first.AddConstant<uint32_t>(7, 0x01020304u);
    first.AddConstant<uint8_t>(2, uint8_t{0xAB});
    first.AddConstant<uint64_t>(12, 0x1122334455667788ull);

    SpecializationConstants second;
    second.AddConstant<uint64_t>(12, 0x1122334455667788ull);
    second.AddConstant<uint32_t>(7, 0x01020304u);
    second.AddConstant<uint8_t>(2, uint8_t{0xAB});

    EXPECT_EQ(first.GetHash(), second.GetHash());
#if defined(_LIBCPP_VERSION)
    // The hash of an integer is the standard library's own; this value is libc++'s.
    EXPECT_EQ(first.GetHash(), 0x5c8fc797709701b5ull);
#endif
}
