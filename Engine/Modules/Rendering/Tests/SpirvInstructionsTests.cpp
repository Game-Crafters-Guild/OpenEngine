// The SPIR-V reader of the Rendering module. Where supportsShaderFloat64 is false, the Vulkan device refuses a
// module that declares Float64; bytes the reader does not take as a module go to the driver as they are. The
// execution-mode read gives the literal operands of the first declaration of a mode (WebGPU reads LocalSize).

#include <gtest/gtest.h>

#include "Source/Materials/Shader/SpirvInstructions.h"

#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{
constexpr uint32_t kCapabilityShader = 1;
constexpr uint32_t kCapabilityInt64 = 11;
constexpr uint32_t kUnknownCapability = 0x7FFF0001u;
constexpr uint32_t kOpMemoryModel = 14;
constexpr uint32_t kOpCapabilityWord = (2u << Spirv::kWordCountShift) | Spirv::kOpCapability;
constexpr uint32_t kExecutionModeOriginUpperLeft = 7;
constexpr uint32_t kExecutionModeEarlyFragmentTests = 9;
constexpr uint32_t kExecutionModeDepthReplacing = 12;
constexpr uint32_t kExecutionModeDepthLess = 15;
constexpr uint32_t kExecutionModeMaximallyReconverges = 6023;
constexpr uint32_t kEntryPointId = 4;

// The first word of an instruction of `wordCount` words.
uint32_t Instruction(uint32_t wordCount, uint32_t opcode)
{
    return (wordCount << Spirv::kWordCountShift) | opcode;
}

// A module header (magic, version 1.0, generator, bound, schema) and the instruction words after it.
std::vector<uint32_t> Module(const std::vector<uint32_t>& instructions)
{
    std::vector<uint32_t> words{Spirv::kMagicNumber, 0x00010000u, 0u, 16u, 0u};
    words.insert(words.end(), instructions.begin(), instructions.end());
    return words;
}

std::vector<uint8_t> Bytes(const std::vector<uint32_t>& words)
{
    std::vector<uint8_t> bytes(words.size() * sizeof(uint32_t));
    std::memcpy(bytes.data(), words.data(), bytes.size());
    return bytes;
}

// The word with its four bytes in the opposite order.
uint32_t SwapByteOrder(uint32_t word)
{
    uint32_t swapped = 0;
    for (size_t byte = 0; byte < sizeof(uint32_t); ++byte)
        swapped = (swapped << 8) | ((word >> (8 * byte)) & 0xFFu);
    return swapped;
}

// What the device does with the bytes where supportsShaderFloat64 is false: true when it refuses them.
bool Refused(const std::vector<uint8_t>& bytes)
{
    const std::optional<std::vector<uint32_t>> words = ReadSpirvWords(bytes);
    return words && SpirvDeclaresCapability(*words, Spirv::kCapabilityFloat64);
}

struct WalkOutcome
{
    bool WellFormed = false;
    int Visited = 0;
};

WalkOutcome WalkAll(std::span<const uint32_t> words)
{
    WalkOutcome outcome{};
    outcome.WellFormed = ForEachSpirvInstruction(words, [&outcome](uint32_t, std::span<const uint32_t>) {
        ++outcome.Visited;
        return true;
    });
    return outcome;
}
} // namespace

TEST(SpirvInstructions, Float64AfterOtherCapabilitiesIsRefused)
{
    EXPECT_TRUE(Refused(Bytes(Module({kOpCapabilityWord, kCapabilityShader, kOpCapabilityWord, kCapabilityInt64,
                                      kOpCapabilityWord, Spirv::kCapabilityFloat64}))));
}

TEST(SpirvInstructions, Float64AfterAnUnknownCapabilityIsRefused)
{
    EXPECT_TRUE(
        Refused(Bytes(Module({kOpCapabilityWord, kUnknownCapability, kOpCapabilityWord, Spirv::kCapabilityFloat64}))));
}

TEST(SpirvInstructions, AModuleWithOnlyAnUnknownCapabilityGoesToTheDriver)
{
    EXPECT_FALSE(Refused(Bytes(Module({kOpCapabilityWord, kUnknownCapability}))));
}

// Every OpCapability comes first in a valid module, so the walk stops at OpMemoryModel.
TEST(SpirvInstructions, Float64AfterTheCapabilitySectionGoesToTheDriver)
{
    const uint32_t memoryModelWord = (3u << Spirv::kWordCountShift) | kOpMemoryModel;
    EXPECT_FALSE(Refused(Bytes(Module({kOpCapabilityWord, kCapabilityShader, memoryModelWord, 0u, 1u,
                                       kOpCapabilityWord, Spirv::kCapabilityFloat64}))));
}

TEST(SpirvInstructions, ACapabilityWithAWrongWordCountGoesToTheDriver)
{
    const uint32_t threeWordCapability = (3u << Spirv::kWordCountShift) | Spirv::kOpCapability;
    EXPECT_FALSE(Refused(Bytes(Module({threeWordCapability, Spirv::kCapabilityFloat64, 0u}))));
}

TEST(SpirvInstructions, AWordCountOfZeroEndsTheWalkAndGoesToTheDriver)
{
    EXPECT_FALSE(Refused(Bytes(Module({Spirv::kOpCapability, kOpCapabilityWord, Spirv::kCapabilityFloat64}))));
}

TEST(SpirvInstructions, AnInstructionThatRunsPastTheEndIsNotReadAndGoesToTheDriver)
{
    const uint32_t capabilityPastTheEnd = (3u << Spirv::kWordCountShift) | Spirv::kOpCapability;
    const std::vector<uint32_t> words = Module({capabilityPastTheEnd, Spirv::kCapabilityFloat64});
    int visited = 0;
    ForEachSpirvInstruction(words, [&visited](uint32_t, std::span<const uint32_t>) {
        ++visited;
        return true;
    });
    EXPECT_EQ(visited, 0);
    EXPECT_FALSE(Refused(Bytes(words)));
}

TEST(SpirvInstructions, BytesShorterThanTheHeaderAreNoModuleAndGoToTheDriver)
{
    std::vector<uint32_t> words = Module({});
    words.pop_back();
    EXPECT_FALSE(ReadSpirvWords(Bytes(words)).has_value());
}

TEST(SpirvInstructions, ASizeThatIsNotAMultipleOfFourIsNoModuleAndGoesToTheDriver)
{
    std::vector<uint8_t> bytes = Bytes(Module({kOpCapabilityWord, Spirv::kCapabilityFloat64}));
    bytes.push_back(0);
    EXPECT_FALSE(ReadSpirvWords(bytes).has_value());
    EXPECT_FALSE(Refused(bytes));
}

TEST(SpirvInstructions, AWrongMagicNumberIsNoModuleAndGoesToTheDriver)
{
    std::vector<uint32_t> words = Module({kOpCapabilityWord, Spirv::kCapabilityFloat64});
    words[0] = 0x12345678u;
    EXPECT_FALSE(ReadSpirvWords(Bytes(words)).has_value());
    EXPECT_FALSE(Refused(Bytes(words)));
}

// SPIR-V lets a module use either byte order, but the reader takes the host byte order only. So a byte-swapped
// module that declares Float64 is not refused and goes to the driver.
TEST(SpirvInstructions, AByteSwappedModuleIsNoModuleAndGoesToTheDriver)
{
    std::vector<uint32_t> words = Module({kOpCapabilityWord, Spirv::kCapabilityFloat64});
    for (uint32_t& word : words)
        word = SwapByteOrder(word);
    EXPECT_FALSE(ReadSpirvWords(Bytes(words)).has_value());
    EXPECT_FALSE(Refused(Bytes(words)));
}

TEST(SpirvInstructions, EmptyCodeIsNoModuleAndGoesToTheDriver)
{
    EXPECT_FALSE(ReadSpirvWords(std::vector<uint8_t>{}).has_value());
}

TEST(SpirvExecutionModeOperands, ReturnsTheLiteralOperandsOfTheDeclaredMode)
{
    const std::vector<uint32_t> module = Module({
        Instruction(3, Spirv::kOpExecutionMode), kEntryPointId, kExecutionModeOriginUpperLeft,
        Instruction(6, Spirv::kOpExecutionMode), kEntryPointId, Spirv::kExecutionModeLocalSize, 8u, 4u, 1u,
    });
    const auto localSize = SpirvExecutionModeOperands(module, Spirv::kExecutionModeLocalSize);
    ASSERT_TRUE(localSize.has_value());
    EXPECT_EQ(std::vector<uint32_t>(localSize->begin(), localSize->end()), (std::vector<uint32_t>{8u, 4u, 1u}));
    const auto origin = SpirvExecutionModeOperands(module, kExecutionModeOriginUpperLeft);
    ASSERT_TRUE(origin.has_value());
    EXPECT_TRUE(origin->empty());
}

TEST(SpirvExecutionModeOperands, NulloptWhenTheModuleDoesNotDeclareTheMode)
{
    EXPECT_FALSE(SpirvExecutionModeOperands(
                     Module({Instruction(3, Spirv::kOpExecutionMode), kEntryPointId, kExecutionModeOriginUpperLeft}),
                     kExecutionModeEarlyFragmentTests)
                     .has_value());
    // The mode's value in the same place of another instruction is not a declaration.
    EXPECT_FALSE(SpirvExecutionModeOperands(
                     Module({Instruction(3, Spirv::kOpDecorate), kEntryPointId, kExecutionModeEarlyFragmentTests}),
                     kExecutionModeEarlyFragmentTests)
                     .has_value());
    EXPECT_FALSE(SpirvExecutionModeOperands(Module({}), kExecutionModeOriginUpperLeft).has_value());
}

TEST(SpirvExecutionModeOperands, StopsAtATruncatedOrMalformedModule)
{
    // The instruction claims six words, but the module ends one word short, after five.
    EXPECT_FALSE(SpirvExecutionModeOperands(Module({Instruction(6, Spirv::kOpExecutionMode), kEntryPointId,
                                                    Spirv::kExecutionModeLocalSize, 8u, 4u}),
                                            Spirv::kExecutionModeLocalSize)
                     .has_value());
    // A word count of zero ends the walk: a declaration after it is not read, one before it is.
    const std::vector<uint32_t> module = Module({
        Instruction(3, Spirv::kOpExecutionMode), kEntryPointId, kExecutionModeOriginUpperLeft,
        0u,
        Instruction(3, Spirv::kOpExecutionMode), kEntryPointId, kExecutionModeEarlyFragmentTests,
    });
    EXPECT_TRUE(SpirvExecutionModeOperands(module, kExecutionModeOriginUpperLeft).has_value());
    EXPECT_FALSE(SpirvExecutionModeOperands(module, kExecutionModeEarlyFragmentTests).has_value());
    // Shorter than the header.
    const std::vector<uint32_t> headerOnly{Spirv::kMagicNumber, 0x00010000u};
    EXPECT_FALSE(SpirvExecutionModeOperands(headerOnly, kExecutionModeOriginUpperLeft).has_value());
}

TEST(SpirvExecutionModeOperands, AModeDeclaredTwiceReadsTheFirstDeclaration)
{
    const std::vector<uint32_t> module = Module({
        Instruction(6, Spirv::kOpExecutionMode), kEntryPointId, Spirv::kExecutionModeLocalSize, 8u, 4u, 1u,
        Instruction(6, Spirv::kOpExecutionMode), kEntryPointId, Spirv::kExecutionModeLocalSize, 64u, 1u, 1u,
    });
    const auto localSize = SpirvExecutionModeOperands(module, Spirv::kExecutionModeLocalSize);
    ASSERT_TRUE(localSize.has_value());
    EXPECT_EQ(std::vector<uint32_t>(localSize->begin(), localSize->end()), (std::vector<uint32_t>{8u, 4u, 1u}));
}

// The first declaration is returned whatever its operand count. DeclaredWorkgroupSize (WebGPU) then gives no
// size for this module: it takes a LocalSize of three operands only, and does not read the later one.
TEST(SpirvExecutionModeOperands, TheFirstDeclarationIsReadWhateverItsOperandCount)
{
    const std::vector<uint32_t> module = Module({
        Instruction(5, Spirv::kOpExecutionMode), kEntryPointId, Spirv::kExecutionModeLocalSize, 8u, 4u,
        Instruction(6, Spirv::kOpExecutionMode), kEntryPointId, Spirv::kExecutionModeLocalSize, 64u, 1u, 1u,
    });
    const auto localSize = SpirvExecutionModeOperands(module, Spirv::kExecutionModeLocalSize);
    ASSERT_TRUE(localSize.has_value());
    EXPECT_EQ(std::vector<uint32_t>(localSize->begin(), localSize->end()), (std::vector<uint32_t>{8u, 4u}));
}

// An OpExecutionMode of one or two words names no mode: the walk skips it and reads a later declaration.
TEST(SpirvExecutionModeOperands, AnExecutionModeOfOneOrTwoWordsIsSkippedAndTheWalkGoesOn)
{
    const std::vector<uint32_t> module = Module({
        Instruction(1, Spirv::kOpExecutionMode),
        Instruction(2, Spirv::kOpExecutionMode), kEntryPointId,
        Instruction(3, Spirv::kOpExecutionMode), kEntryPointId, kExecutionModeEarlyFragmentTests,
    });
    EXPECT_TRUE(SpirvExecutionModeOperands(module, kExecutionModeEarlyFragmentTests).has_value());
}

TEST(SpirvExecutionModeOperands, RejectsWrongMagicNumberInWordStream)
{
    std::vector<uint32_t> module = Module({
        Instruction(6, Spirv::kOpExecutionMode), kEntryPointId, Spirv::kExecutionModeLocalSize, 8u, 4u, 1u,
    });
    module[0] = 0x12345678u;
    EXPECT_FALSE(SpirvExecutionModeOperands(module, Spirv::kExecutionModeLocalSize).has_value());
}

TEST(SpirvExecutionModeOperands, ReadsMultipleExecutionModesInOneModule)
{
    const std::vector<uint32_t> module = Module({
        Instruction(3, Spirv::kOpExecutionMode), kEntryPointId, kExecutionModeDepthReplacing,
        Instruction(3, Spirv::kOpExecutionMode), kEntryPointId, kExecutionModeDepthLess,
        Instruction(3, Spirv::kOpExecutionMode), kEntryPointId, kExecutionModeMaximallyReconverges,
        Instruction(6, Spirv::kOpExecutionMode), kEntryPointId, Spirv::kExecutionModeLocalSize, 16u, 8u, 1u,
    });
    EXPECT_TRUE(SpirvExecutionModeOperands(module, kExecutionModeDepthReplacing).has_value());
    EXPECT_TRUE(SpirvExecutionModeOperands(module, kExecutionModeDepthLess).has_value());
    EXPECT_TRUE(SpirvExecutionModeOperands(module, kExecutionModeMaximallyReconverges).has_value());
    const auto localSize = SpirvExecutionModeOperands(module, Spirv::kExecutionModeLocalSize);
    ASSERT_TRUE(localSize.has_value());
    EXPECT_EQ(std::vector<uint32_t>(localSize->begin(), localSize->end()), (std::vector<uint32_t>{16u, 8u, 1u}));
}

TEST(SpirvInstructions, WalkReturnsFalseForShortHeaderWrongMagicZeroWordCountAndTruncation)
{
    const WalkOutcome empty = WalkAll(std::vector<uint32_t>{});
    EXPECT_FALSE(empty.WellFormed);
    EXPECT_EQ(empty.Visited, 0);

    const WalkOutcome shortHeader = WalkAll(std::vector<uint32_t>{Spirv::kMagicNumber, 0x00010000u, 0u, 16u});
    EXPECT_FALSE(shortHeader.WellFormed);
    EXPECT_EQ(shortHeader.Visited, 0);

    std::vector<uint32_t> badMagic = Module({kOpCapabilityWord, kCapabilityShader});
    badMagic[0] = 0x12345678u;
    const WalkOutcome wrongMagic = WalkAll(badMagic);
    EXPECT_FALSE(wrongMagic.WellFormed);
    EXPECT_EQ(wrongMagic.Visited, 0);

    const WalkOutcome zeroWordCount =
        WalkAll(Module({kOpCapabilityWord, kCapabilityShader, 0u, kOpCapabilityWord, kCapabilityInt64}));
    EXPECT_FALSE(zeroWordCount.WellFormed);
    EXPECT_EQ(zeroWordCount.Visited, 1);

    const WalkOutcome truncated =
        WalkAll(Module({kOpCapabilityWord, kCapabilityShader, Instruction(4, Spirv::kOpExecutionMode), kEntryPointId}));
    EXPECT_FALSE(truncated.WellFormed);
    EXPECT_EQ(truncated.Visited, 1);
}

TEST(SpirvInstructions, WalkReturnsTrueOnCompleteWalkAndEarlyStop)
{
    const WalkOutcome headerOnly = WalkAll(Module({}));
    EXPECT_TRUE(headerOnly.WellFormed);
    EXPECT_EQ(headerOnly.Visited, 0);

    const std::vector<uint32_t> twoInstructions = Module({
        kOpCapabilityWord, kCapabilityShader,
        Instruction(3, Spirv::kOpExecutionMode), kEntryPointId, kExecutionModeOriginUpperLeft,
    });
    std::vector<uint32_t> opcodes;
    EXPECT_TRUE(ForEachSpirvInstruction(twoInstructions, [&opcodes](uint32_t opcode, std::span<const uint32_t>) {
        opcodes.push_back(opcode);
        return true;
    }));
    EXPECT_EQ(opcodes, (std::vector<uint32_t>{Spirv::kOpCapability, Spirv::kOpExecutionMode}));

    // An early stop returns true even when malformed words follow the stopped instruction.
    const std::vector<uint32_t> stopBeforeZero = Module({kOpCapabilityWord, kCapabilityShader, 0u});
    int visited = 0;
    EXPECT_TRUE(ForEachSpirvInstruction(stopBeforeZero, [&visited](uint32_t, std::span<const uint32_t>) {
        ++visited;
        return false;
    }));
    EXPECT_EQ(visited, 1);
}
