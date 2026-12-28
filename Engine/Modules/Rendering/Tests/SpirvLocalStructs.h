#pragma once

#include "../Source/Materials/Shader/SpirvInstructions.h"
#include "Types/FlatSet.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace GameEngine::Rendering::Tests
{
struct LocalStructs
{
    bool Declared = false; // the module has a struct of that name
    size_t Locals = 0;     // variables and parameters of functions that hold the whole struct
};

namespace LocalStructDetail
{
inline constexpr uint32_t kStorageClassFunction = 7;

// True when the literal string that starts at words[0] is `name`.
inline bool IsLiteral(std::span<const uint32_t> words, std::string_view name)
{
    const std::string_view bytes(reinterpret_cast<const char*>(words.data()), words.size_bytes());
    return bytes.substr(0, bytes.find('\0')) == name;
}
} // namespace LocalStructDetail

/// Counts the function-local variables and parameters of the struct named `name`. A buffer's struct and its local
/// form have one name and two type ids. The module must keep its debug names and must not be optimized: spirv-opt
/// turns a local struct into one variable for each member.
inline LocalStructs ReadLocalStructs(std::span<const uint8_t> module, std::string_view name)
{
    LocalStructs result;
    const std::optional<std::vector<uint32_t>> words = ReadSpirvWords(module);
    if (!words)
    {
        ADD_FAILURE() << "invalid SPIR-V header (" << module.size() << " bytes)";
        return result;
    }
    FlatSet<uint32_t> named;
    FlatSet<uint32_t> localPointers;
    const auto visit = [&](uint32_t opcode, std::span<const uint32_t> operands) {
        if (opcode == Spirv::kOpName && operands.size() >= 2 && LocalStructDetail::IsLiteral(operands.subspan(1), name))
            named.Insert(operands[0]);
        else if (opcode == Spirv::kOpTypeStruct && !operands.empty() && named.Contains(operands[0]))
            result.Declared = true;
        else if (opcode == Spirv::kOpTypePointer && operands.size() == 3 &&
                 operands[1] == LocalStructDetail::kStorageClassFunction && named.Contains(operands[2]))
            localPointers.Insert(operands[0]);
        else if ((opcode == Spirv::kOpVariable || opcode == Spirv::kOpFunctionParameter) && operands.size() >= 2 &&
                 localPointers.Contains(operands[0]))
            ++result.Locals;
        return true;
    };
    EXPECT_TRUE(ForEachSpirvInstruction(*words, visit)) << "malformed SPIR-V instruction stream";
    return result;
}
} // namespace GameEngine::Rendering::Tests
