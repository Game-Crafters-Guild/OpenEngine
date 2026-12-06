// Unit tests for WebGpuSpirvRewriter: combined image sampler splitting, storage-buffer
// NonReadable stripping, atomic operand copies, and malformed or no-op pass-through.

#include "Source/WebGPU/WebGpuSpirvRewriter.h"
#include "Source/Materials/Shader/SpirvInstructions.h"

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine::Rendering;

namespace
{

constexpr uint32_t kSamplerOffset = 64u;
constexpr uint32_t kExecutionModelGlCompute = 5u;
constexpr uint32_t kMainNameWord0 = 0x6E69616Du; // "main"
constexpr uint32_t kOpTypeBool = 20u;
constexpr uint32_t kOpTypeArray = 28u;
constexpr uint32_t kOpAccessChain = 65u;
constexpr uint32_t kOpSelect = 169u;

uint32_t EncodeInstruction(uint32_t wordCount, uint32_t opcode)
{
    return (wordCount << Spirv::kWordCountShift) | opcode;
}

std::vector<uint32_t> BuildModule(uint32_t bound, const std::vector<uint32_t>& body)
{
    std::vector<uint32_t> words{Spirv::kMagicNumber, 0x00010000u, 0u, bound, 0u};
    words.insert(words.end(), body.begin(), body.end());
    return words;
}

size_t CountOpcode(std::span<const uint32_t> words, uint32_t targetOpcode)
{
    size_t count = 0;
    ForEachSpirvInstruction(words, [targetOpcode, &count](uint32_t opcode, std::span<const uint32_t>) {
        if (opcode == targetOpcode)
        {
            ++count;
        }
        return true;
    });
    return count;
}

size_t CountNonReadableDecorations(std::span<const uint32_t> words)
{
    size_t count = 0u;
    ForEachSpirvInstruction(words, [&count](uint32_t opcode, std::span<const uint32_t> operands) {
        const bool isVariableNonReadable =
            opcode == Spirv::kOpDecorate && operands.size() >= 2u && operands[1] == Spirv::kDecorationNonReadable;
        const bool isMemberNonReadable =
            opcode == Spirv::kOpMemberDecorate && operands.size() >= 3u && operands[2] == Spirv::kDecorationNonReadable;
        if (isVariableNonReadable || isMemberNonReadable)
        {
            ++count;
        }
        return true;
    });
    return count;
}

size_t FirstFunctionCallArgumentCount(std::span<const uint32_t> words)
{
    size_t argumentCount = 0u;
    ForEachSpirvInstruction(words, [&argumentCount](uint32_t opcode, std::span<const uint32_t> operands) {
        if (opcode == Spirv::kOpFunctionCall && operands.size() >= 3u)
        {
            argumentCount = operands.size() - 3u;
            return false;
        }
        return true;
    });
    return argumentCount;
}

std::vector<uint32_t> CollectBindings(std::span<const uint32_t> words)
{
    std::vector<uint32_t> bindings;
    ForEachSpirvInstruction(words, [&bindings](uint32_t opcode, std::span<const uint32_t> operands) {
        if (opcode == Spirv::kOpDecorate && operands.size() >= 3 && operands[1] == Spirv::kDecorationBinding)
        {
            bindings.push_back(operands[2]);
        }
        return true;
    });
    std::sort(bindings.begin(), bindings.end());
    return bindings;
}

uint32_t FindVariableWithBinding(std::span<const uint32_t> words, uint32_t targetBinding)
{
    uint32_t found = 0u;
    ForEachSpirvInstruction(words, [targetBinding, &found](uint32_t opcode, std::span<const uint32_t> operands) {
        if (opcode == Spirv::kOpDecorate && operands.size() >= 3 && operands[1] == Spirv::kDecorationBinding &&
            operands[2] == targetBinding)
        {
            found = operands[0];
            return false;
        }
        return true;
    });
    return found;
}

std::vector<uint32_t> CollectEntryPointInterfaces(std::span<const uint32_t> words)
{
    std::vector<uint32_t> interfaces;
    ForEachSpirvInstruction(words, [&interfaces](uint32_t opcode, std::span<const uint32_t> operands) {
        if (opcode != Spirv::kOpEntryPoint || operands.size() < 3u)
        {
            return true;
        }
        size_t interfaceStart = operands.size();
        for (size_t wordIndex = 2u; wordIndex < operands.size(); ++wordIndex)
        {
            const uint32_t word = operands[wordIndex];
            if ((word & 0x000000FFu) == 0u || (word & 0x0000FF00u) == 0u || (word & 0x00FF0000u) == 0u ||
                (word & 0xFF000000u) == 0u)
            {
                interfaceStart = wordIndex + 1u;
                break;
            }
        }
        for (size_t wordIndex = interfaceStart; wordIndex < operands.size(); ++wordIndex)
        {
            interfaces.push_back(operands[wordIndex]);
        }
        return false;
    });
    return interfaces;
}

// Returns true when every OpType* operand id referenced before OpFunction is defined ahead of its use.
bool TypesDominateGlobalUses(std::span<const uint32_t> words)
{
    std::vector<uint32_t> definedAt(words[Spirv::kBoundWordIndex], UINT32_MAX);
    uint32_t instructionIndex = 0;
    bool validOrder = true;
    ForEachSpirvInstruction(words, [&definedAt, &instructionIndex](uint32_t opcode, std::span<const uint32_t> operands) {
        if (opcode == Spirv::kOpFunction)
        {
            return false;
        }
        if (opcode >= Spirv::kOpTypeVoid && opcode <= Spirv::kOpTypeLast && !operands.empty() &&
            operands[0] < definedAt.size())
        {
            definedAt[operands[0]] = instructionIndex;
        }
        ++instructionIndex;
        return true;
    });
    instructionIndex = 0;
    ForEachSpirvInstruction(
        words, [&definedAt, &instructionIndex, &validOrder](uint32_t opcode, std::span<const uint32_t> operands) {
            if (opcode == Spirv::kOpFunction)
            {
                return false;
            }
            if (opcode >= Spirv::kOpTypeVoid && opcode != Spirv::kOpDecorate && opcode != Spirv::kOpMemberDecorate)
            {
                const size_t firstUse = (opcode == Spirv::kOpVariable) ? 0u : 1u;
                for (size_t operandIndex = firstUse; operandIndex < operands.size(); ++operandIndex)
                {
                    if (opcode == Spirv::kOpVariable && operandIndex != 0u)
                    {
                        continue;
                    }
                    if (opcode == Spirv::kOpTypePointer && operandIndex != 2u)
                    {
                        continue;
                    }
                    if (operands[operandIndex] < definedAt.size() && definedAt[operands[operandIndex]] != UINT32_MAX &&
                        definedAt[operands[operandIndex]] >= instructionIndex)
                    {
                        validOrder = false;
                        return false;
                    }
                }
            }
            ++instructionIndex;
            return true;
        });
    return validOrder;
}

std::vector<uint32_t> BuildModuleWithExtraFunctionType(const std::vector<uint32_t>& extraInstruction)
{
    std::vector<uint32_t> body{
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationBinding, 0,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(3, Spirv::kOpTypeFloat), 3, 32,
    };
    body.insert(body.end(), extraInstruction.begin(), extraInstruction.end());
    body.insert(body.end(), {
        EncodeInstruction(9, Spirv::kOpTypeImage), 6, 3, 1, 0, 0, 0, 1, 0,
        EncodeInstruction(3, Spirv::kOpTypeSampledImage), 7, 6,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 11, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 12,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    });
    return BuildModule(20u, body);
}

std::vector<uint32_t> BuildModuleWithTrailingWord(uint32_t trailingWord)
{
    return BuildModule(25u, {
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationBinding, 0,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(3, Spirv::kOpTypeFloat), 3, 32,
        EncodeInstruction(9, Spirv::kOpTypeImage), 6, 3, 1, 0, 0, 0, 1, 0,
        EncodeInstruction(3, Spirv::kOpTypeSampledImage), 7, 6,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(2, Spirv::kOpTypeSampler), 13,
        EncodeInstruction(4, Spirv::kOpTypePointer), 14, Spirv::kStorageClassUniformConstant, 13,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 18, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 19,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
        trailingWord,
    });
}

std::vector<uint32_t> BuildCombinedSamplerCallWithWriteOnlyBuffer(uint32_t callArgumentId)
{
    return BuildModule(26u, {
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationBinding, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 13, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 13, Spirv::kDecorationBinding, 1,
        EncodeInstruction(4, Spirv::kOpDecorate), 16, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 16, Spirv::kDecorationBinding, 2,
        EncodeInstruction(3, Spirv::kOpDecorate), 16, Spirv::kDecorationNonReadable,
        EncodeInstruction(4, Spirv::kOpMemberDecorate), 14, 0, Spirv::kDecorationNonReadable,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(3, Spirv::kOpTypeFloat), 3, 32,
        EncodeInstruction(4, Spirv::kOpTypeInt), 4, 32, 0,
        EncodeInstruction(4, Spirv::kOpConstant), 4, 5, 2,
        EncodeInstruction(4, Spirv::kOpConstant), 4, 10, 0,
        EncodeInstruction(9, Spirv::kOpTypeImage), 6, 3, 1, 0, 0, 0, 1, 0,
        EncodeInstruction(3, Spirv::kOpTypeSampledImage), 7, 6,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(4, kOpTypeArray), 11, 7, 5,
        EncodeInstruction(4, Spirv::kOpTypePointer), 12, Spirv::kStorageClassUniformConstant, 11,
        EncodeInstruction(4, Spirv::kOpVariable), 12, 13, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(3, Spirv::kOpTypeStruct), 14, 4,
        EncodeInstruction(4, Spirv::kOpTypePointer), 15, Spirv::kStorageClassStorageBuffer, 14,
        EncodeInstruction(4, Spirv::kOpVariable), 15, 16, Spirv::kStorageClassStorageBuffer,
        EncodeInstruction(4, Spirv::kOpTypeFunction), 17, 1, 8,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 18, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 19,
        EncodeInstruction(5, kOpAccessChain), 8, 20, 13, 10,
        EncodeInstruction(5, Spirv::kOpFunctionCall), 1, 21, 22, callArgumentId,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
        EncodeInstruction(5, Spirv::kOpFunction), 1, 22, 0, 17,
        EncodeInstruction(3, Spirv::kOpFunctionParameter), 8, 23,
        EncodeInstruction(2, Spirv::kOpLabel), 24,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    });
}

} // namespace

TEST(WebGpuSpirvRewriter, NoOpWhenModuleHasNoCombinedSamplersWriteOnlyBuffersOrAtomics)
{
    const std::vector<uint32_t> module = BuildModule(10u, {
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 3, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 4,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    });
    EXPECT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset).empty());
}

TEST(WebGpuSpirvRewriter, MalformedOrTruncatedModuleReturnsEmpty)
{
    const std::vector<uint32_t> headerOnly{Spirv::kMagicNumber, 0x00010000u};
    EXPECT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(headerOnly, kSamplerOffset).empty());

    const std::vector<uint32_t> zeroWordCount = BuildModule(10u, {Spirv::kOpTypeSampledImage, 1, 2});
    EXPECT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(zeroWordCount, kSamplerOffset).empty());

    std::vector<uint32_t> validBase = BuildModuleWithTrailingWord(0u);
    validBase.pop_back();
    ASSERT_FALSE(WebGpuSpirvRewriter::PrepareForWgpu(validBase, kSamplerOffset).empty());

    const std::vector<uint32_t> trailingZeroWordCount = BuildModuleWithTrailingWord(0u);
    EXPECT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(trailingZeroWordCount, kSamplerOffset).empty());

    const std::vector<uint32_t> trailingTruncated =
        BuildModuleWithTrailingWord(EncodeInstruction(4, Spirv::kOpDecorate));
    EXPECT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(trailingTruncated, kSamplerOffset).empty());

    std::vector<uint32_t> badMagic = validBase;
    badMagic[0] = 0x12345678u;
    EXPECT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(badMagic, kSamplerOffset).empty());
}

TEST(WebGpuSpirvRewriter, RejectsModuleWhoseHeaderBoundExceedsModuleWordCount)
{
    const std::vector<uint32_t> body{
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationBinding, 0,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(3, Spirv::kOpTypeFloat), 3, 32,
        EncodeInstruction(9, Spirv::kOpTypeImage), 6, 3, 1, 0, 0, 0, 1, 0,
        EncodeInstruction(3, Spirv::kOpTypeSampledImage), 7, 6,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 11, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 12,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    };
    const uint32_t totalWords = static_cast<uint32_t>(Spirv::kHeaderWords + body.size());
    const std::vector<uint32_t> slightlyOverBound = BuildModule(totalWords + 1u, body);
    ASSERT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(slightlyOverBound, kSamplerOffset).empty());

    const std::vector<uint32_t> hugeBound = BuildModule(0x40000000u, body);
    EXPECT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(hugeBound, kSamplerOffset).empty());
}

TEST(WebGpuSpirvRewriter, SplitsOpImageQueryOnCombinedSamplerAndRemovesOpImage)
{
    // Models cluster_depth_minmax.comp: combined sampler2D at binding 0, OpLoad -> OpImage -> OpImageQuerySizeLod.
    const std::vector<uint32_t> module = BuildModule(20u, {
        EncodeInstruction(6, Spirv::kOpEntryPoint), kExecutionModelGlCompute, 11, kMainNameWord0, 0u, 9,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationBinding, 0,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(3, Spirv::kOpTypeFloat), 3, 32,
        EncodeInstruction(4, Spirv::kOpTypeInt), 4, 32, 1,
        EncodeInstruction(4, Spirv::kOpTypeVector), 5, 4, 2,
        EncodeInstruction(9, Spirv::kOpTypeImage), 6, 3, 1, 0, 0, 0, 1, 0,
        EncodeInstruction(3, Spirv::kOpTypeSampledImage), 7, 6,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(4, Spirv::kOpConstant), 4, 10, 0,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 11, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 12,
        EncodeInstruction(4, Spirv::kOpLoad), 7, 13, 9,
        EncodeInstruction(4, Spirv::kOpImage), 6, 14, 13,
        EncodeInstruction(5, Spirv::kOpImageQuerySizeLod), 5, 15, 14, 10,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    });

    const std::vector<uint32_t> rewritten = WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset);
    ASSERT_FALSE(rewritten.empty());
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpImage), 0u);
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpSampledImage), 0u);
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpTypeSampler), 1u);
    EXPECT_EQ(CollectBindings(rewritten), (std::vector<uint32_t>{0u, 64u}));
    EXPECT_TRUE(TypesDominateGlobalUses(rewritten));

    const uint32_t samplerVariableId = FindVariableWithBinding(rewritten, 64u);
    ASSERT_NE(samplerVariableId, 0u);
    EXPECT_EQ(CollectEntryPointInterfaces(rewritten), (std::vector<uint32_t>{9u, samplerVariableId}));

    // OpImageQuerySizeLod reads %13 (the direct OpLoad of the image) instead of deleted %14.
    uint32_t queriedImage = 0u;
    ForEachSpirvInstruction(rewritten, [&queriedImage](uint32_t opcode, std::span<const uint32_t> operands) {
        if (opcode == Spirv::kOpImageQuerySizeLod && operands.size() >= 3)
        {
            queriedImage = operands[2];
        }
        return true;
    });
    EXPECT_EQ(queriedImage, 13u);
}

TEST(WebGpuSpirvRewriter, SplitsSampledAndQueriedCombinedSamplerIntoInlineOpSampledImage)
{
    const std::vector<uint32_t> module = BuildModule(25u, {
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationBinding, 3,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(3, Spirv::kOpTypeFloat), 3, 32,
        EncodeInstruction(4, Spirv::kOpTypeVector), 4, 3, 2,
        EncodeInstruction(4, Spirv::kOpTypeVector), 5, 3, 4,
        EncodeInstruction(9, Spirv::kOpTypeImage), 6, 3, 1, 0, 0, 0, 1, 0,
        EncodeInstruction(3, Spirv::kOpTypeSampledImage), 7, 6,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(4, Spirv::kOpTypeInt), 10, 32, 1,
        EncodeInstruction(4, Spirv::kOpTypeVector), 15, 10, 2,
        EncodeInstruction(4, Spirv::kOpConstant), 10, 16, 0,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 11, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 12,
        EncodeInstruction(4, Spirv::kOpLoad), 7, 13, 9,
        EncodeInstruction(4, Spirv::kOpImage), 6, 17, 13,
        EncodeInstruction(5, Spirv::kOpImageQuerySizeLod), 15, 18, 17, 16,
        EncodeInstruction(5, Spirv::kOpImageSampleImplicitLod), 5, 14, 13, 4,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    });

    const std::vector<uint32_t> rewritten = WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset);
    ASSERT_FALSE(rewritten.empty());
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpImage), 0u);
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpSampledImage), 1u);
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpLoad), 2u);
    EXPECT_EQ(CollectBindings(rewritten), (std::vector<uint32_t>{3u, 67u}));
    EXPECT_TRUE(TypesDominateGlobalUses(rewritten));
}

TEST(WebGpuSpirvRewriter, MultisampledCombinedSamplerEmitsNoSamplerBinding)
{
    // MS operand (word 6 of OpTypeImage) is 1: sampler2DMS has no sampler in WebGPU.
    const std::vector<uint32_t> module = BuildModule(20u, {
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationBinding, 2,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(3, Spirv::kOpTypeFloat), 3, 32,
        EncodeInstruction(4, Spirv::kOpTypeInt), 4, 32, 1,
        EncodeInstruction(4, Spirv::kOpTypeVector), 5, 4, 2,
        EncodeInstruction(9, Spirv::kOpTypeImage), 6, 3, 1, 0, 0, 1, 1, 0,
        EncodeInstruction(3, Spirv::kOpTypeSampledImage), 7, 6,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(4, Spirv::kOpConstant), 4, 10, 0,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 11, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 12,
        EncodeInstruction(4, Spirv::kOpLoad), 7, 13, 9,
        EncodeInstruction(4, Spirv::kOpImage), 6, 14, 13,
        EncodeInstruction(5, Spirv::kOpImageQuerySizeLod), 5, 15, 14, 10,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    });

    const std::vector<uint32_t> rewritten = WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset);
    ASSERT_FALSE(rewritten.empty());
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpTypeSampler), 0u);
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpImage), 0u);
    EXPECT_EQ(CollectBindings(rewritten), (std::vector<uint32_t>{2u}));
}

TEST(WebGpuSpirvRewriter, HoistsLateDeclaredSamplerAndImagePointerTypes)
{
    // Late OpTypeSampler and late OpTypePointer UniformConstant %img declared after the combined variable.
    const std::vector<uint32_t> module = BuildModule(25u, {
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationBinding, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 15, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 15, Spirv::kDecorationBinding, 1,
        EncodeInstruction(4, Spirv::kOpDecorate), 17, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 17, Spirv::kDecorationBinding, 2,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(3, Spirv::kOpTypeFloat), 3, 32,
        EncodeInstruction(9, Spirv::kOpTypeImage), 6, 3, 1, 0, 0, 0, 1, 0,
        EncodeInstruction(3, Spirv::kOpTypeSampledImage), 7, 6,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(2, Spirv::kOpTypeSampler), 13,
        EncodeInstruction(4, Spirv::kOpTypePointer), 14, Spirv::kStorageClassUniformConstant, 13,
        EncodeInstruction(4, Spirv::kOpVariable), 14, 15, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(4, Spirv::kOpTypePointer), 16, Spirv::kStorageClassUniformConstant, 6,
        EncodeInstruction(4, Spirv::kOpVariable), 16, 17, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 18, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 19,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    });

    const std::vector<uint32_t> rewritten = WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset);
    ASSERT_FALSE(rewritten.empty());
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpTypeSampler), 1u);
    EXPECT_EQ(CollectBindings(rewritten), (std::vector<uint32_t>{0u, 1u, 2u, 64u}));
    EXPECT_TRUE(TypesDominateGlobalUses(rewritten));
}

TEST(WebGpuSpirvRewriter, ExpandsCombinedSamplerFunctionParametersAndCalls)
{
    const std::vector<uint32_t> module = BuildModule(25u, {
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationBinding, 1,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(3, Spirv::kOpTypeFloat), 3, 32,
        EncodeInstruction(4, Spirv::kOpTypeVector), 5, 3, 4,
        EncodeInstruction(9, Spirv::kOpTypeImage), 6, 3, 1, 0, 0, 0, 1, 0,
        EncodeInstruction(3, Spirv::kOpTypeSampledImage), 7, 6,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(4, Spirv::kOpTypeFunction), 10, 1, 8,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 11, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 12,
        EncodeInstruction(5, Spirv::kOpFunctionCall), 1, 13, 14, 9,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
        EncodeInstruction(5, Spirv::kOpFunction), 1, 14, 0, 10,
        EncodeInstruction(3, Spirv::kOpFunctionParameter), 8, 15,
        EncodeInstruction(2, Spirv::kOpLabel), 16,
        EncodeInstruction(4, Spirv::kOpLoad), 7, 17, 15,
        EncodeInstruction(5, Spirv::kOpImageSampleImplicitLod), 5, 18, 17, 5,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    });

    const std::vector<uint32_t> rewritten = WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset);
    ASSERT_FALSE(rewritten.empty());
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpFunctionParameter), 2u);
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpSampledImage), 1u);
    EXPECT_TRUE(TypesDominateGlobalUses(rewritten));

    // OpFunctionCall carries two arguments (image pointer and sampler pointer).
    size_t callArgumentCount = 0u;
    ForEachSpirvInstruction(rewritten, [&callArgumentCount](uint32_t opcode, std::span<const uint32_t> operands) {
        if (opcode == Spirv::kOpFunctionCall)
        {
            callArgumentCount = operands.size() - 3u;
        }
        return true;
    });
    EXPECT_EQ(callArgumentCount, 2u);
}

TEST(WebGpuSpirvRewriter, StripsNonReadableFromStorageBuffersButPreservesStorageImages)
{
    const std::vector<uint32_t> module = BuildModule(20u, {
        EncodeInstruction(3, Spirv::kOpDecorate), 5, Spirv::kDecorationNonReadable,
        EncodeInstruction(4, Spirv::kOpMemberDecorate), 3, 0, Spirv::kDecorationNonReadable,
        EncodeInstruction(3, Spirv::kOpDecorate), 9, Spirv::kDecorationNonReadable,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(4, Spirv::kOpTypeInt), 2, 32, 0,
        EncodeInstruction(3, Spirv::kOpTypeStruct), 3, 2,
        EncodeInstruction(4, Spirv::kOpTypePointer), 4, Spirv::kStorageClassUniform, 3,
        EncodeInstruction(4, Spirv::kOpVariable), 4, 5, Spirv::kStorageClassUniform,
        EncodeInstruction(9, Spirv::kOpTypeImage), 7, 2, 1, 0, 0, 0, 2, 0,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
    });

    const std::vector<uint32_t> rewritten = WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset);
    ASSERT_FALSE(rewritten.empty());

    size_t bufferNonReadable = 0u;
    size_t imageNonReadable = 0u;
    ForEachSpirvInstruction(
        rewritten, [&bufferNonReadable, &imageNonReadable](uint32_t opcode, std::span<const uint32_t> operands) {
            if (opcode == Spirv::kOpDecorate && operands.size() >= 2 && operands[1] == Spirv::kDecorationNonReadable)
            {
                if (operands[0] == 5u)
                {
                    ++bufferNonReadable;
                }
                if (operands[0] == 9u)
                {
                    ++imageNonReadable;
                }
            }
            if (opcode == Spirv::kOpMemberDecorate && operands.size() >= 3 &&
                operands[2] == Spirv::kDecorationNonReadable && operands[0] == 3u)
            {
                ++bufferNonReadable;
            }
            return true;
        });
    EXPECT_EQ(bufferNonReadable, 0u);
    EXPECT_EQ(imageNonReadable, 1u);
}

TEST(WebGpuSpirvRewriter, CopiesNonConstantAtomicValueOperandsIntoBlock)
{
    const std::vector<uint32_t> module = BuildModule(16u, {
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(4, Spirv::kOpTypeInt), 3, 32, 0,
        EncodeInstruction(4, Spirv::kOpTypePointer), 4, Spirv::kStorageClassWorkgroup, 3,
        EncodeInstruction(4, Spirv::kOpVariable), 4, 5, Spirv::kStorageClassWorkgroup,
        EncodeInstruction(4, Spirv::kOpConstant), 3, 6, 1,
        EncodeInstruction(4, Spirv::kOpConstant), 3, 7, 0,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 8, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 9,
        EncodeInstruction(4, Spirv::kOpLoad), 3, 10, 5,
        // Non-constant operand %10 is copied; constant operand %6 is not.
        EncodeInstruction(7, Spirv::kOpAtomicUMin), 3, 11, 5, 6, 7, 10,
        EncodeInstruction(7, Spirv::kOpAtomicUMin), 3, 12, 5, 6, 7, 6,
        EncodeInstruction(9, Spirv::kOpAtomicCompareExchange), 3, 13, 5, 6, 7, 7, 10, 10,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    });

    const std::vector<uint32_t> rewritten = WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset);
    ASSERT_FALSE(rewritten.empty());
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpCopyObject), 3u);
}

TEST(WebGpuSpirvRewriter, RefusesModuleWhoseFunctionTypeIdExceedsBoundOrIsTruncated)
{
    // A duplicate-signature function type whose result id is outside the header bound.
    const std::vector<uint32_t> duplicateSignatureOutOfBound =
        BuildModuleWithExtraFunctionType({EncodeInstruction(3, Spirv::kOpTypeFunction), 20, 1});
    ASSERT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(duplicateSignatureOutOfBound, kSamplerOffset).empty());

    // A unique-signature function type whose result id is outside the header bound.
    const std::vector<uint32_t> uniqueSignatureOutOfBound =
        BuildModuleWithExtraFunctionType({EncodeInstruction(3, Spirv::kOpTypeFunction), 20, 3});
    ASSERT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(uniqueSignatureOutOfBound, kSamplerOffset).empty());

    // A function type with too few words for a return type.
    const std::vector<uint32_t> truncatedFunctionType =
        BuildModuleWithExtraFunctionType({EncodeInstruction(2, Spirv::kOpTypeFunction), 15});
    EXPECT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(truncatedFunctionType, kSamplerOffset).empty());
}

TEST(WebGpuSpirvRewriter, RefusesModuleWithTruncatedSamplerOrPointerType)
{
    // A sampler or pointer type with too few words at the end of the module.
    const std::vector<uint32_t> truncatedSampler =
        BuildModuleWithTrailingWord(EncodeInstruction(1, Spirv::kOpTypeSampler));
    ASSERT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(truncatedSampler, kSamplerOffset).empty());

    const std::vector<uint32_t> truncatedPointer =
        BuildModuleWithTrailingWord(EncodeInstruction(1, Spirv::kOpTypePointer));
    EXPECT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(truncatedPointer, kSamplerOffset).empty());
}

TEST(WebGpuSpirvRewriter, RefusesModuleWhenFunctionCallReplacesSplitPointerArgumentWithOutOfBoundId)
{
    // A call argument that, after the image replacement, names no split pointer.
    const std::vector<uint32_t> module = BuildModule(22u, {
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationBinding, 1,
        EncodeInstruction(4, Spirv::kOpDecorate), 17, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 17, Spirv::kDecorationBinding, 2,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(3, Spirv::kOpTypeFloat), 3, 32,
        EncodeInstruction(4, Spirv::kOpTypeVector), 4, 3, 2,
        EncodeInstruction(4, Spirv::kOpTypeVector), 5, 3, 4,
        EncodeInstruction(9, Spirv::kOpTypeImage), 6, 3, 1, 0, 0, 0, 1, 0,
        EncodeInstruction(3, Spirv::kOpTypeSampledImage), 7, 6,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 17, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(4, Spirv::kOpTypeFunction), 10, 1, 8,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 11, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 12,
        EncodeInstruction(4, Spirv::kOpLoad), 7, 13, 9,
        EncodeInstruction(4, Spirv::kOpImage), 6, 17, 13,
        EncodeInstruction(5, Spirv::kOpImageSampleImplicitLod), 5, 18, 13, 4,
        EncodeInstruction(5, Spirv::kOpFunctionCall), 1, 19, 14, 17,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
        EncodeInstruction(5, Spirv::kOpFunction), 1, 14, 0, 10,
        EncodeInstruction(3, Spirv::kOpFunctionParameter), 8, 15,
        EncodeInstruction(2, Spirv::kOpLabel), 16,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    });

    EXPECT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset).empty());
}

TEST(WebGpuSpirvRewriter, UnsupportedCombinedSamplerSplitStillStripsStorageBufferNonReadable)
{
    // A module that passes a descriptor-array combined sampler to a helper function and has a write-only buffer.
    const std::vector<uint32_t> module = BuildCombinedSamplerCallWithWriteOnlyBuffer(20u);

    const std::vector<uint32_t> rewritten = WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset);
    ASSERT_FALSE(rewritten.empty());
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpTypeSampler), 0u);
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpFunctionParameter), 1u);
    EXPECT_EQ(CollectBindings(rewritten), (std::vector<uint32_t>{0u, 1u, 2u}));
    EXPECT_EQ(CountNonReadableDecorations(rewritten), 0u);
    EXPECT_EQ(FirstFunctionCallArgumentCount(rewritten), 1u);
}

TEST(WebGpuSpirvRewriter, UnsupportedOpImageSlotStillStripsStorageBufferNonReadable)
{
    // A module that uses an OpImage extracted from a combined sampler in an unknown operand slot and has a write-only buffer.
    const std::vector<uint32_t> module = BuildModule(25u, {
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationBinding, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 16, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 16, Spirv::kDecorationBinding, 1,
        EncodeInstruction(3, Spirv::kOpDecorate), 16, Spirv::kDecorationNonReadable,
        EncodeInstruction(4, Spirv::kOpMemberDecorate), 14, 0, Spirv::kDecorationNonReadable,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(3, Spirv::kOpTypeFloat), 3, 32,
        EncodeInstruction(4, Spirv::kOpTypeInt), 4, 32, 0,
        EncodeInstruction(2, kOpTypeBool), 5,
        EncodeInstruction(3, Spirv::kOpConstantTrue), 5, 10,
        EncodeInstruction(9, Spirv::kOpTypeImage), 6, 3, 1, 0, 0, 0, 1, 0,
        EncodeInstruction(3, Spirv::kOpTypeSampledImage), 7, 6,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(3, Spirv::kOpTypeStruct), 14, 4,
        EncodeInstruction(4, Spirv::kOpTypePointer), 15, Spirv::kStorageClassStorageBuffer, 14,
        EncodeInstruction(4, Spirv::kOpVariable), 15, 16, Spirv::kStorageClassStorageBuffer,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 18, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 19,
        EncodeInstruction(4, Spirv::kOpLoad), 7, 20, 9,
        EncodeInstruction(4, Spirv::kOpImage), 6, 21, 20,
        EncodeInstruction(6, kOpSelect), 6, 22, 10, 21, 21,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    });

    const std::vector<uint32_t> rewritten = WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset);
    ASSERT_FALSE(rewritten.empty());
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpTypeSampler), 0u);
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpImage), 1u);
    EXPECT_EQ(CollectBindings(rewritten), (std::vector<uint32_t>{0u, 1u}));
    EXPECT_EQ(CountNonReadableDecorations(rewritten), 0u);
}

TEST(WebGpuSpirvRewriter, UnsupportedMultisampledCombinedSamplerStillStripsStorageBufferNonReadable)
{
    // A module that uses a multisampled combined sampler directly as a sampled image and has a write-only buffer.
    const std::vector<uint32_t> module = BuildModule(25u, {
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 9, Spirv::kDecorationBinding, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 16, Spirv::kDecorationDescriptorSet, 0,
        EncodeInstruction(4, Spirv::kOpDecorate), 16, Spirv::kDecorationBinding, 1,
        EncodeInstruction(3, Spirv::kOpDecorate), 16, Spirv::kDecorationNonReadable,
        EncodeInstruction(4, Spirv::kOpMemberDecorate), 14, 0, Spirv::kDecorationNonReadable,
        EncodeInstruction(2, Spirv::kOpTypeVoid), 1,
        EncodeInstruction(3, Spirv::kOpTypeFunction), 2, 1,
        EncodeInstruction(3, Spirv::kOpTypeFloat), 3, 32,
        EncodeInstruction(4, Spirv::kOpTypeInt), 4, 32, 0,
        EncodeInstruction(4, Spirv::kOpTypeVector), 5, 3, 4,
        EncodeInstruction(4, Spirv::kOpTypeVector), 10, 3, 2,
        EncodeInstruction(3, Spirv::kOpConstantNull), 10, 11,
        EncodeInstruction(9, Spirv::kOpTypeImage), 6, 3, 1, 0, 0, 1, 1, 0,
        EncodeInstruction(3, Spirv::kOpTypeSampledImage), 7, 6,
        EncodeInstruction(4, Spirv::kOpTypePointer), 8, Spirv::kStorageClassUniformConstant, 7,
        EncodeInstruction(4, Spirv::kOpVariable), 8, 9, Spirv::kStorageClassUniformConstant,
        EncodeInstruction(3, Spirv::kOpTypeStruct), 14, 4,
        EncodeInstruction(4, Spirv::kOpTypePointer), 15, Spirv::kStorageClassStorageBuffer, 14,
        EncodeInstruction(4, Spirv::kOpVariable), 15, 16, Spirv::kStorageClassStorageBuffer,
        EncodeInstruction(5, Spirv::kOpFunction), 1, 18, 0, 2,
        EncodeInstruction(2, Spirv::kOpLabel), 19,
        EncodeInstruction(4, Spirv::kOpLoad), 7, 20, 9,
        EncodeInstruction(5, Spirv::kOpImageSampleImplicitLod), 5, 21, 20, 11,
        EncodeInstruction(1, Spirv::kOpReturn),
        EncodeInstruction(1, Spirv::kOpFunctionEnd),
    });

    const std::vector<uint32_t> rewritten = WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset);
    ASSERT_FALSE(rewritten.empty());
    EXPECT_EQ(CountOpcode(rewritten, Spirv::kOpTypeSampler), 0u);
    EXPECT_EQ(CollectBindings(rewritten), (std::vector<uint32_t>{0u, 1u}));
    EXPECT_EQ(CountNonReadableDecorations(rewritten), 0u);
}

TEST(WebGpuSpirvRewriter, RefusesMalformedCallArgumentWithoutRunningLaterPasses)
{
    // A call argument outside the header bound in a module that also carries a write-only buffer.
    const std::vector<uint32_t> module = BuildCombinedSamplerCallWithWriteOnlyBuffer(26u);
    EXPECT_TRUE(WebGpuSpirvRewriter::PrepareForWgpu(module, kSamplerOffset).empty());
}
