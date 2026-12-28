// In the full-profile UI SDF fragment shaders, an image access whose image comes through a function parameter
// carries NonUniform (GE_SLUG_NONUNIFORM in UI/slug_functions.glsl). Without it, a driver can draw a glyph with the
// curves of another font in the same wave. Only the compiled module shows the decoration, so the test reads it.

#include <gtest/gtest.h>

#include "Rendering/Common/Utils.h"
#include "Source/Materials/Shader/SpirvInstructions.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{
constexpr uint32_t kDecorationNonUniform = 5300;
constexpr uint32_t kChainLimit = 8;

// SPIR-V unified1 opcodes of the image instructions that Spirv:: does not name.
constexpr uint32_t kOpImageSampleExplicitLod = 88;
constexpr uint32_t kOpImageSampleDrefImplicitLod = 89;
constexpr uint32_t kOpImageSampleDrefExplicitLod = 90;
constexpr uint32_t kOpImageSampleProjImplicitLod = 91;
constexpr uint32_t kOpImageSampleProjExplicitLod = 92;
constexpr uint32_t kOpImageSampleProjDrefImplicitLod = 93;
constexpr uint32_t kOpImageSampleProjDrefExplicitLod = 94;
constexpr uint32_t kOpImageGather = 96;
constexpr uint32_t kOpImageDrefGather = 97;

// Image instructions (SPIR-V unified1 opcode values) and the operand index of their image, counted after the
// first instruction word. Instructions with a result put the result type and the result id first.
struct ImageAccessOp
{
    uint32_t Opcode;
    uint32_t ImageOperand;
};

constexpr ImageAccessOp kImageAccessOps[] = {
    {Spirv::kOpImageSampleImplicitLod, 2},
    {kOpImageSampleExplicitLod, 2},
    {kOpImageSampleDrefImplicitLod, 2},
    {kOpImageSampleDrefExplicitLod, 2},
    {kOpImageSampleProjImplicitLod, 2},
    {kOpImageSampleProjExplicitLod, 2},
    {kOpImageSampleProjDrefImplicitLod, 2},
    {kOpImageSampleProjDrefExplicitLod, 2},
    {Spirv::kOpImageFetch, 2},
    {kOpImageGather, 2},
    {kOpImageDrefGather, 2},
    {Spirv::kOpImageRead, 2},
    {Spirv::kOpImageWrite, 0},
    {Spirv::kOpImageQuerySizeLod, 2},
    {Spirv::kOpImageQuerySize, 2},
    {Spirv::kOpImageQueryLevels, 2},
    {Spirv::kOpImageQuerySamples, 2},
};

// The full-profile variants of ui_sdf.frag (Engine/Modules/Rendering/CMakeLists.txt, UI_SDF_VARIANTS).
constexpr const char* kFullProfileBlobs[] = {
    "ui_sdf.frag.spv",
    "ui_sdf_subpixel.frag.spv",
    "ui_sdf_encoded.frag.spv",
    "ui_sdf_subpixel_encoded.frag.spv",
};

struct ParameterAccessScan
{
    bool Valid = false;
    uint32_t ParameterAccesses = 0;          // image accesses whose chain ends at a function parameter
    std::vector<std::string> Undecorated;    // "<function> word <n>" for each access that lacks NonUniform
};

struct ParameterAccessVisitor
{
    std::span<const uint32_t> Words;
    FlatMap<uint32_t, uint32_t> Source;      // result id -> the id it reads its image from
    FlatSet<uint32_t> Parameters;
    FlatSet<uint32_t> NonUniform;
    FlatMap<uint32_t, std::string> Names;
    struct Access
    {
        uint32_t Image = 0;
        uint32_t Function = 0;
        size_t Word = 0;
    };
    std::vector<Access> Accesses;
    uint32_t CurrentFunction = 0;

    bool Visit(uint32_t opcode, std::span<const uint32_t> operands)
    {
        switch (opcode)
        {
        case Spirv::kOpName:
            if (operands.size() >= 2)
                Names.InsertOrAssign(operands[0], ReadLiteralString(operands.subspan(1)));
            break;
        case Spirv::kOpDecorate:
            if (operands.size() >= 2 && operands[1] == kDecorationNonUniform)
                NonUniform.Insert(operands[0]);
            break;
        case Spirv::kOpFunction:
            if (operands.size() >= 2)
                CurrentFunction = operands[1];
            break;
        case Spirv::kOpFunctionParameter:
            if (operands.size() >= 2)
                Parameters.Insert(operands[1]);
            break;
        case Spirv::kOpLoad:
        case Spirv::kOpCopyObject:
        case Spirv::kOpSampledImage:
        case Spirv::kOpImage:
            if (operands.size() >= 3)
                Source.InsertOrAssign(operands[1], operands[2]);
            break;
        default:
            for (const ImageAccessOp& op : kImageAccessOps)
            {
                if (op.Opcode == opcode && operands.size() > op.ImageOperand)
                {
                    const size_t word = static_cast<size_t>(operands.data() - Words.data());
                    Accesses.push_back({operands[op.ImageOperand], CurrentFunction, word});
                    break;
                }
            }
            break;
        }
        return true;
    }

    static std::string ReadLiteralString(std::span<const uint32_t> words)
    {
        std::string text(reinterpret_cast<const char*>(words.data()), words.size() * sizeof(uint32_t));
        return text.substr(0, text.find('\0'));
    }

    ParameterAccessScan Finish() const
    {
        ParameterAccessScan scan;
        scan.Valid = true;
        for (const Access& access : Accesses)
        {
            bool decorated = false;
            uint32_t id = access.Image;
            for (uint32_t step = 0; step < kChainLimit; ++step)
            {
                decorated = decorated || NonUniform.Contains(id);
                const uint32_t* next = Source.Find(id);
                if (!next)
                    break;
                id = *next;
            }
            decorated = decorated || NonUniform.Contains(id);
            if (!Parameters.Contains(id))
                continue;
            ++scan.ParameterAccesses;
            if (!decorated)
            {
                const std::string* name = Names.Find(access.Function);
                scan.Undecorated.push_back((name ? *name : std::string("<unnamed>")) + " word " +
                                           std::to_string(access.Word));
            }
        }
        return scan;
    }
};

ParameterAccessScan ScanBlob(const char* blob)
{
    const std::filesystem::path path = std::filesystem::path(RENDERING_SHADER_OUTPUT_DIR) / blob;
    const std::vector<uint8_t> bytes = Utils::ReadFile(path.string());
    const std::optional<std::vector<uint32_t>> words = ReadSpirvWords(bytes);
    if (!words)
    {
        ADD_FAILURE() << "cannot read " << path.string() << " as SPIR-V (CompileShaders not built?)";
        return {};
    }
    ParameterAccessVisitor visitor;
    visitor.Words = *words;
    if (!ForEachSpirvInstruction(*words, [&visitor](uint32_t opcode, std::span<const uint32_t> operands) {
            return visitor.Visit(opcode, operands);
        }))
    {
        ADD_FAILURE() << path.string() << ": malformed instruction stream";
        return {};
    }
    return visitor.Finish();
}
} // namespace

TEST(UISdfNonUniformAccess, ParameterImageAccessesInFullProfileBlobsAreNonUniform)
{
    for (const char* blob : kFullProfileBlobs)
    {
        SCOPED_TRACE(blob);
        const ParameterAccessScan scan = ScanBlob(blob);
        ASSERT_TRUE(scan.Valid);
        // slugRender and slugOutlineDistance fetch through parameters. With a count of zero, the walk misses
        // them and the next check proves nothing.
        EXPECT_GT(scan.ParameterAccesses, 0u);
        EXPECT_TRUE(scan.Undecorated.empty())
            << scan.Undecorated.size() << " image accesses through a parameter lack NonUniform, first: "
            << scan.Undecorated.front();
    }
}
