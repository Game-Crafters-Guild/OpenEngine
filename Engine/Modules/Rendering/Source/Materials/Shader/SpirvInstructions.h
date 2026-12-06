#pragma once

// The words of a SPIR-V module and a walk over its instructions, for the backends that read a module before
// they hand it on. Private to the Rendering module.

#include "Rendering/ShaderCache/ShaderStageRecord.h"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

namespace GameEngine::Rendering
{
namespace Spirv
{
inline constexpr size_t kHeaderWords = 5;
inline constexpr uint32_t kMagicNumber = 0x07230203u;
inline constexpr size_t kBoundWordIndex = 3;
// The first word of an instruction holds the word count in its high 16 bits and the opcode in its low 16 bits.
inline constexpr uint32_t kWordCountShift = 16;
inline constexpr uint32_t kOpcodeMask = 0xFFFFu;

inline constexpr uint32_t kOpUndef = 1;
inline constexpr uint32_t kOpName = 5;
inline constexpr uint32_t kOpEntryPoint = 15;
inline constexpr uint32_t kOpExecutionMode = 16;
inline constexpr uint32_t kOpCapability = 17;
inline constexpr uint32_t kOpTypeVoid = 19;
inline constexpr uint32_t kOpTypeInt = 21;
inline constexpr uint32_t kOpTypeFloat = 22;
inline constexpr uint32_t kOpTypeVector = 23;
inline constexpr uint32_t kOpTypeImage = 25;
inline constexpr uint32_t kOpTypeSampler = 26;
inline constexpr uint32_t kOpTypeSampledImage = 27;
inline constexpr uint32_t kOpTypeStruct = 30;
inline constexpr uint32_t kOpTypePointer = 32;
inline constexpr uint32_t kOpTypeFunction = 33;
inline constexpr uint32_t kOpTypeLast = 39;
inline constexpr uint32_t kOpConstantTrue = 41;
inline constexpr uint32_t kOpConstant = 43;
inline constexpr uint32_t kOpConstantNull = 46;
inline constexpr uint32_t kOpSpecConstantTrue = 48;
inline constexpr uint32_t kOpSpecConstantOp = 52;
inline constexpr uint32_t kOpFunction = 54;
inline constexpr uint32_t kOpFunctionParameter = 55;
inline constexpr uint32_t kOpFunctionEnd = 56;
inline constexpr uint32_t kOpFunctionCall = 57;
inline constexpr uint32_t kOpVariable = 59;
inline constexpr uint32_t kOpLoad = 61;
inline constexpr uint32_t kOpDecorate = 71;
inline constexpr uint32_t kOpMemberDecorate = 72;
inline constexpr uint32_t kOpDecorationGroup = 73;
inline constexpr uint32_t kOpGroupDecorate = 74;
inline constexpr uint32_t kOpGroupMemberDecorate = 75;
inline constexpr uint32_t kOpCopyObject = 83;
inline constexpr uint32_t kOpSampledImage = 86;
inline constexpr uint32_t kOpImageSampleImplicitLod = 87;
inline constexpr uint32_t kOpImageFetch = 95;
inline constexpr uint32_t kOpImageRead = 98;
inline constexpr uint32_t kOpImageWrite = 99;
inline constexpr uint32_t kOpImage = 100;
inline constexpr uint32_t kOpImageQueryFormat = 101;
inline constexpr uint32_t kOpImageQueryOrder = 102;
inline constexpr uint32_t kOpImageQuerySizeLod = 103;
inline constexpr uint32_t kOpImageQuerySize = 104;
inline constexpr uint32_t kOpImageQueryLevels = 106;
inline constexpr uint32_t kOpImageQuerySamples = 107;
inline constexpr uint32_t kOpAtomicExchange = 229;
inline constexpr uint32_t kOpAtomicCompareExchange = 230;
inline constexpr uint32_t kOpAtomicCompareExchangeWeak = 231;
inline constexpr uint32_t kOpAtomicIAdd = 234;
inline constexpr uint32_t kOpAtomicISub = 235;
inline constexpr uint32_t kOpAtomicSMin = 236;
inline constexpr uint32_t kOpAtomicUMin = 237;
inline constexpr uint32_t kOpAtomicSMax = 238;
inline constexpr uint32_t kOpAtomicUMax = 239;
inline constexpr uint32_t kOpAtomicAnd = 240;
inline constexpr uint32_t kOpAtomicOr = 241;
inline constexpr uint32_t kOpAtomicXor = 242;
inline constexpr uint32_t kOpLabel = 248;
inline constexpr uint32_t kOpReturn = 253;
inline constexpr uint32_t kOpImageSparseFetch = 308;
inline constexpr uint32_t kOpImageSparseRead = 320;
inline constexpr uint32_t kOpDecorateId = 332;
inline constexpr uint32_t kOpDecorateString = 5632;
inline constexpr uint32_t kOpMemberDecorateString = 5633;

inline constexpr uint32_t kStorageClassUniformConstant = 0;
inline constexpr uint32_t kStorageClassUniform = 2;
inline constexpr uint32_t kStorageClassWorkgroup = 4;
inline constexpr uint32_t kStorageClassStorageBuffer = 12;

inline constexpr uint32_t kDecorationNonReadable = 25;
inline constexpr uint32_t kDecorationBinding = 33;
inline constexpr uint32_t kDecorationDescriptorSet = 34;

inline constexpr uint32_t kCapabilityFloat64 = 10;
inline constexpr uint32_t kExecutionModeLocalSize = 17;
} // namespace Spirv

/// The module's words in host order. Nullopt when the bytes are not a SPIR-V module: shorter than the header,
/// a size that is not a multiple of 4, or a first word that is not the magic number in host order.
inline std::optional<std::vector<uint32_t>> ReadSpirvWords(std::span<const uint8_t> bytes)
{
    if (bytes.size() % sizeof(uint32_t) != 0 || bytes.size() < Spirv::kHeaderWords * sizeof(uint32_t) ||
        !IsSpirvModule(bytes))
    {
        return std::nullopt;
    }
    std::vector<uint32_t> words(bytes.size() / sizeof(uint32_t));
    std::memcpy(words.data(), bytes.data(), bytes.size());
    return words;
}

/// Calls visit(opcode, operands) for each instruction after the header, in order. Returns false when words has
/// a short header, wrong magic, a zero word count, or an instruction past the end; returns true when the walk
/// finishes or visit returns false.
template <typename Visit>
    requires std::invocable<Visit&, uint32_t, std::span<const uint32_t>> &&
             std::convertible_to<std::invoke_result_t<Visit&, uint32_t, std::span<const uint32_t>>, bool>
bool ForEachSpirvInstruction(std::span<const uint32_t> words, Visit&& visit)
{
    if (words.size() < Spirv::kHeaderWords || words[0] != Spirv::kMagicNumber)
    {
        return false;
    }
    for (size_t at = Spirv::kHeaderWords; at < words.size();)
    {
        const uint32_t wordCount = words[at] >> Spirv::kWordCountShift;
        const uint32_t opcode = words[at] & Spirv::kOpcodeMask;
        if (wordCount == 0 || wordCount > words.size() - at)
        {
            return false;
        }
        if (!visit(opcode, words.subspan(at + 1, wordCount - 1)))
        {
            return true;
        }
        at += wordCount;
    }
    return true;
}

/// True when an OpCapability of the module's leading capability section names `capability`. The SPIR-V logical
/// layout puts every OpCapability first, so the walk stops at the first other instruction.
inline bool SpirvDeclaresCapability(std::span<const uint32_t> words, uint32_t capability)
{
    bool declared = false;
    ForEachSpirvInstruction(words, [capability, &declared](uint32_t opcode, std::span<const uint32_t> operands) {
        if (opcode != Spirv::kOpCapability || operands.size() != 1)
        {
            return false;
        }
        declared = operands[0] == capability;
        return !declared;
    });
    return declared;
}

/// The literal operands of the first OpExecutionMode that declares `mode`, on any entry point, whatever their
/// count. Nullopt when none comes before the end of the module or before its first malformed instruction.
inline std::optional<std::span<const uint32_t>> SpirvExecutionModeOperands(std::span<const uint32_t> words,
                                                                          uint32_t mode)
{
    std::optional<std::span<const uint32_t>> found;
    ForEachSpirvInstruction(words, [mode, &found](uint32_t opcode, std::span<const uint32_t> operands) {
        // OpExecutionMode: the entry point id, the mode, then the mode's literal operands.
        if (opcode != Spirv::kOpExecutionMode || operands.size() < 2 || operands[1] != mode)
        {
            return true;
        }
        found = operands.subspan(2);
        return false;
    });
    return found;
}

} // namespace GameEngine::Rendering
