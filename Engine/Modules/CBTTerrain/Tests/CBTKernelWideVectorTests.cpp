// The compiled CBT kernels carry no 64-bit integer VECTOR arithmetic or conversion.
//
// Trap: on the NVIDIA driver, a chain of 64-bit integer vector ops (a vector multiply-add of the
// barycentric weights and a vector-to-float conversion) can evaluate as a lane sum, (u+v, u+v), on
// a fraction of invocations; observed after a terrain re-provision with blocking readbacks between
// frames. Each affected bisector caches a degenerate sliver, which Classify culls and then freezes
// on. The kernels therefore do every 64-bit operation on scalars (cbt_domain.glsl,
// cbt_kernels.comp), which is exact and costs nothing, and this test holds the compiled blobs to
// it: the source can drift back to a vector form through a helper, a macro or a refactor without
// anyone reading the SPIR-V.
//
// The check walks the instruction stream (not a byte search: an opcode's value can occur inside a
// literal or an id). Loads, stores, composite construction and extraction of a 64-bit vector are
// data movement and allowed; integer arithmetic, shifts, bitwise ops and conversions are not.

#include <gtest/gtest.h>

#include "CBTTestHarness.h"
#include "Source/Materials/Shader/SpirvInstructions.h"
#include "Types/FlatSet.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine::CBTTerrain::Test;

namespace
{
constexpr uint32_t kWideIntegerBits = 64u;

struct ForbiddenOp
{
    uint32_t Opcode;
    const char* Name;
};

// Integer arithmetic, shifts, bitwise ops and conversions (SPIR-V unified1 opcode values).
constexpr ForbiddenOp kForbiddenOnWideVectors[] = {
    {109u, "OpConvertFToU"},        {110u, "OpConvertFToS"},       {111u, "OpConvertSToF"},
    {112u, "OpConvertUToF"},        {113u, "OpUConvert"},          {114u, "OpSConvert"},
    {124u, "OpBitcast"},            {126u, "OpSNegate"},           {128u, "OpIAdd"},
    {130u, "OpISub"},               {132u, "OpIMul"},              {134u, "OpUDiv"},
    {135u, "OpSDiv"},               {137u, "OpUMod"},              {138u, "OpSRem"},
    {139u, "OpSMod"},               {194u, "OpShiftRightLogical"}, {195u, "OpShiftRightArithmetic"},
    {196u, "OpShiftLeftLogical"},   {197u, "OpBitwiseOr"},         {198u, "OpBitwiseXor"},
    {199u, "OpBitwiseAnd"},         {200u, "OpNot"},
};

const char* ForbiddenOpName(uint32_t opcode)
{
    for (const ForbiddenOp& op : kForbiddenOnWideVectors)
        if (op.Opcode == opcode)
            return op.Name;
    return nullptr;
}

struct WideVectorScan
{
    bool Valid = false;             // the module parsed from magic to its last instruction
    uint32_t WideVectorTypes = 0;   // 64-bit integer vector types the module declares
    std::vector<std::string> Offenders; // "<op> at word <n>", in module order
    std::string Error;
};

struct WideVectorVisitor
{
    std::span<const uint32_t> Words;
    GameEngine::FlatSet<uint32_t> WideIntegers;
    GameEngine::FlatSet<uint32_t> WideVectorTypes;
    GameEngine::FlatSet<uint32_t> WideVectorValues;
    WideVectorScan Scan;

    bool Visit(uint32_t opcode, std::span<const uint32_t> operands)
    {
        if (opcode == GameEngine::Rendering::Spirv::kOpTypeInt && operands.size() >= 2u &&
            operands[1] == kWideIntegerBits)
            WideIntegers.Insert(operands[0]);
        else if (opcode == GameEngine::Rendering::Spirv::kOpTypeVector && operands.size() >= 2u &&
                 WideIntegers.Contains(operands[1]))
            WideVectorTypes.Insert(operands[0]);
        else if (operands.size() >= 2u && WideVectorTypes.Contains(operands[0]))
            WideVectorValues.Insert(operands[1]);

        if (const char* name = ForbiddenOpName(opcode); name && operands.size() >= 2u)
        {
            bool wide = WideVectorTypes.Contains(operands[0]);
            for (size_t operandIndex = 2u; operandIndex < operands.size() && !wide; ++operandIndex)
                wide = WideVectorValues.Contains(operands[operandIndex]);
            if (wide)
            {
                const size_t wordOffset = static_cast<size_t>(operands.data() - Words.data()) - 1u;
                Scan.Offenders.push_back(std::string(name) + " at word " + std::to_string(wordOffset));
            }
        }
        return true;
    }
};

// One forward pass. The logical layout puts every name and decoration before the type section, so
// once a 64-bit vector type exists, an instruction whose first operand word is that type id is a
// result-typed instruction producing a value of it.
WideVectorScan ScanWideVectorOps(const std::vector<uint32_t>& words)
{
    WideVectorVisitor visitor{words};
    const bool wellFormed = GameEngine::Rendering::ForEachSpirvInstruction(
        words, [&visitor](uint32_t opcode, std::span<const uint32_t> operands) {
            return visitor.Visit(opcode, operands);
        });
    if (!wellFormed)
    {
        visitor.Scan.Error = "not a valid SPIR-V module";
        return visitor.Scan;
    }
    visitor.Scan.WideVectorTypes = static_cast<uint32_t>(visitor.WideVectorTypes.Size());
    visitor.Scan.Valid = true;
    return visitor.Scan;
}

std::string Join(const std::vector<std::string>& lines)
{
    std::string out;
    for (const std::string& line : lines)
        out += "\n  " + line;
    return out;
}

// Asserts the blob parses and carries no forbidden op; returns the scan for arm-specific checks.
WideVectorScan ExpectNoWideVectorOps(const char* blob)
{
    const std::filesystem::path path = ShaderOutputDir() / blob;
    const std::vector<uint32_t> words = ReadShaderWords(blob);
    EXPECT_FALSE(words.empty()) << "cannot read " << path.string() << " (CBTCompileShaders not built?)";
    const WideVectorScan scan = ScanWideVectorOps(words);
    EXPECT_TRUE(scan.Valid) << path.string() << ": " << scan.Error;
    EXPECT_TRUE(scan.Offenders.empty())
        << blob << " does 64-bit integer VECTOR arithmetic or conversion; do it per component on "
        << "scalars (see the trap in cbt_domain.glsl):" << Join(scan.Offenders);
    return scan;
}
} // namespace

TEST(CBTKernelWideVectorOps, WideHeapKernelsUseScalar64BitArithmeticOnly)
{
    const WideVectorScan scan = ExpectNoWideVectorOps("cbt_kernels.comp.spv");
    // The wide arm does hold 64-bit vectors (the barycentric walk's state): a scan that saw none
    // would be looking at the wrong module, not proving anything.
    EXPECT_GT(scan.WideVectorTypes, 0u);
}

TEST(CBTKernelWideVectorOps, NarrowHeapKernelsUseScalar64BitArithmeticOnly)
{
    ExpectNoWideVectorOps("cbt_kernels_heap32.comp.spv");
}
