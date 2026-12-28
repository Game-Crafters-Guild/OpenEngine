#pragma once

#include "Source/Materials/Shader/SpirvInstructions.h"
#include "Types/FlatMap.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace GameEngine::Rendering::Tests
{
struct DiscardOrder
{
    bool Discards = false;
    int ExplicitSamplesBeforeFirstDiscard = 0;
    int ExplicitSamplesAfterFirstDiscard = 0;
    int DerivativeReadsAfterFirstDiscard = 0;
};

namespace DiscardDetail
{
// The fragment execution model and SPIR-V opcodes used by the discard checks.
inline constexpr uint32_t kOpImageSampleExplicitLod = 88;
inline constexpr uint32_t kOpKill = 252;
inline constexpr uint32_t kOpTerminateInvocation = 4416;
inline constexpr uint32_t kOpDemoteToHelperInvocation = 5380;
inline constexpr uint32_t kExecutionModelFragment = 4;

// Implicit-LOD samples and their sparse forms, ImageQueryLod, DPdx, DPdy and
// Fwidth (including fine and coarse forms) read quad derivatives.
// ReadDiscardOrder counts these instructions after the first discard.
inline constexpr uint32_t kDerivativeReads[] = {87, 89, 91, 93, 305, 307, 309, 311, 105,
                                                207, 208, 209, 210, 211, 212, 213, 214, 215};

// Operands borrow the word buffer for the duration of ReadDiscardOrder.
using FunctionBodies = FlatMap<uint32_t, std::vector<std::pair<uint32_t, std::span<const uint32_t>>>>;

// The opcodes of `function` in program order, every call expanded in place.
inline void Flatten(const FunctionBodies& functions, uint32_t function, int depth, std::vector<uint32_t>& opcodes)
{
    const auto* found = functions.Find(function);
    ASSERT_NE(found, nullptr) << "unresolved SPIR-V function " << function;
    ASSERT_LE(depth, 64) << "SPIR-V call depth exceeds the discard check's limit";
    for (const auto& [opcode, operands] : *found)
    {
        if (opcode == Spirv::kOpFunctionCall && operands.size() >= 3)
            Flatten(functions, operands[2], depth + 1, opcodes);
        else
            opcodes.push_back(opcode);
    }
}

struct FunctionBodyCollector
{
    FunctionBodies Functions;
    uint32_t Entry = 0;
    uint32_t Current = 0;

    bool Visit(uint32_t opcode, std::span<const uint32_t> operands)
    {
        if (opcode == Spirv::kOpEntryPoint && operands.size() >= 2 && operands[0] == kExecutionModelFragment)
            Entry = operands[1];
        if (opcode == Spirv::kOpFunction && operands.size() >= 2)
            Current = operands[1];
        else if (opcode == Spirv::kOpFunctionEnd)
            Current = 0;
        else if (Current != 0)
            Functions.GetOrInsert(Current).emplace_back(opcode, operands);
        return true;
    }
};

} // namespace DiscardDetail

// Whether `opcode` is a discard. The compiler writes OpKill for SPIR-V 1.5, OpDemoteToHelperInvocation for 1.6.
inline bool IsDiscard(uint32_t opcode)
{
    using namespace DiscardDetail;
    return opcode == kOpKill || opcode == kOpTerminateInvocation || opcode == kOpDemoteToHelperInvocation;
}

// Inspect calls in their order in the fragment program. Both sides of branches contribute.
inline DiscardOrder ReadDiscardOrder(const std::vector<uint8_t>& bytes)
{
    using namespace DiscardDetail;
    const std::optional<std::vector<uint32_t>> words = ReadSpirvWords(bytes);
    if (!words)
    {
        ADD_FAILURE() << "invalid SPIR-V header (" << bytes.size() << " bytes)";
        return {};
    }
    FunctionBodyCollector collector;
    const bool wellFormed =
        ForEachSpirvInstruction(*words, [&collector](uint32_t opcode, std::span<const uint32_t> operands) {
            return collector.Visit(opcode, operands);
        });
    if (!wellFormed)
    {
        ADD_FAILURE() << "malformed SPIR-V instruction stream";
        return {};
    }
    std::vector<uint32_t> opcodes;
    Flatten(collector.Functions, collector.Entry, 0, opcodes);
    DiscardOrder order;
    for (const uint32_t opcode : opcodes)
    {
        if (IsDiscard(opcode))
            order.Discards = true;
        else if (opcode == kOpImageSampleExplicitLod)
        {
            if (order.Discards)
                ++order.ExplicitSamplesAfterFirstDiscard;
            else
                ++order.ExplicitSamplesBeforeFirstDiscard;
        }
        else if (order.Discards && std::find(std::begin(kDerivativeReads), std::end(kDerivativeReads), opcode) !=
                                       std::end(kDerivativeReads))
            ++order.DerivativeReadsAfterFirstDiscard;
    }
    return order;
}
} // namespace GameEngine::Rendering::Tests
