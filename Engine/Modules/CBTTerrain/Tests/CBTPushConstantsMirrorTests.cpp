// The kernels read CBTPushConstants through the GLSL block `pc` in cbt_layout.glsl. The static_assert
// sees only the C++ struct and the compiler sees only the GLSL, so these tests reflect the compiled
// kernels and hold every member to the C++ field it mirrors.

#include "CBTTerrain/CBTLayout.h"
#include "CBTTestHarness.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

using GameEngine::CBTTerrain::CBTPushConstants;
using GameEngine::CBTTerrain::Test::ReadShaderWords;
using GameEngine::Rendering::BaseType;
using GameEngine::Rendering::BlockLayout;
using GameEngine::Rendering::Member;
using GameEngine::Rendering::ReflectionOptions;
using GameEngine::Rendering::ReflectSpirv;
using GameEngine::Rendering::ShaderStageKind;
using GameEngine::Rendering::StageReflectionResult;
using GameEngine::Rendering::TypeKind;

namespace
{
struct MirroredField
{
    const char* GlslName;
    uint32_t Offset;
    uint32_t Size;
    BaseType Base;
};

// The offset, size and base type of one C++ field, read from the struct, so a C++ retype also fails.
template <typename T>
MirroredField Mirror(const char* glslName, T CBTPushConstants::*field)
{
    static_assert(std::is_arithmetic_v<T> && !std::is_same_v<T, bool>,
                  "a push-constant field is an integer or a float; an enum or a bool has no GLSL twin type");
    static const CBTPushConstants kBlock{};
    const std::byte* const start = reinterpret_cast<const std::byte*>(&kBlock);
    const std::byte* const member = reinterpret_cast<const std::byte*>(&(kBlock.*field));
    const BaseType base = std::is_floating_point_v<T> ? BaseType::Float
                          : std::is_signed_v<T>       ? BaseType::Int
                                                      : BaseType::UInt;
    return {glslName, static_cast<uint32_t>(member - start), static_cast<uint32_t>(sizeof(T)), base};
}

// The GLSL spelling of a base type, for the failure message.
const char* BaseTypeName(BaseType base)
{
    switch (base)
    {
    case BaseType::Float:
        return "float";
    case BaseType::Int:
        return "int";
    case BaseType::UInt:
        return "uint";
    case BaseType::Bool:
        return "bool";
    case BaseType::Unknown:
        break;
    }
    return "unknown";
}

// Declaration order of both sides. A field added only to the C++ struct fails the byte count below.
std::vector<MirroredField> MirroredFields()
{
    return {
        Mirror("passIndex", &CBTPushConstants::PassIndex),
        Mirror("baseDepth", &CBTPushConstants::BaseDepth),
        Mirror("poolSize", &CBTPushConstants::PoolSize),
        Mirror("totalElements", &CBTPushConstants::TotalElements),
        Mirror("neighborsReadIsA", &CBTPushConstants::NeighborsReadIsA),
        Mirror("focusRoot", &CBTPushConstants::FocusRoot),
        Mirror("targetDepth", &CBTPushConstants::TargetDepth),
        Mirror("frameIndex", &CBTPushConstants::FrameIndex),
        Mirror("classifyMode", &CBTPushConstants::ClassifyMode),
        Mirror("domainMode", &CBTPushConstants::DomainMode),
        Mirror("dirtyMinU", &CBTPushConstants::DirtyMinU),
        Mirror("dirtyMinV", &CBTPushConstants::DirtyMinV),
        Mirror("dirtyMaxU", &CBTPushConstants::DirtyMaxU),
        Mirror("dirtyMaxV", &CBTPushConstants::DirtyMaxV),
        Mirror("gateVertexEval", &CBTPushConstants::GateVertexEval),
        Mirror("nearFieldGate", &CBTPushConstants::NearFieldGate),
        Mirror("regionFreeMask", &CBTPushConstants::RegionFreeMask),
        Mirror("poolPressure", &CBTPushConstants::PoolPressure),
        Mirror("buildRegionMin", &CBTPushConstants::BuildRegionMin),
        Mirror("buildRegionExtent", &CBTPushConstants::BuildRegionExtent),
        Mirror("settle", &CBTPushConstants::Settle),
        Mirror("census", &CBTPushConstants::Census),
        Mirror("behindEye", &CBTPushConstants::BehindEye),
    };
}

void ExpectBlockMirrorsCpp(const char* blob)
{
    const std::vector<uint32_t> words = ReadShaderWords(blob);
    ASSERT_FALSE(words.empty()) << "cannot read " << blob << " (CBTCompileShaders not built?)";
    StageReflectionResult stage{};
    std::string error;
    ASSERT_TRUE(ReflectSpirv(ShaderStageKind::Compute, words.data(), words.size(), ReflectionOptions{}, stage,
                             &error))
        << blob << ": " << error;
    ASSERT_EQ(stage.Pcr.size(), 1u) << blob << " must declare exactly one push-constant block";
    const BlockLayout& block = stage.Pcr[0].Block;

    const std::vector<MirroredField> fields = MirroredFields();
    uint32_t mirroredBytes = 0u;
    for (const MirroredField& field : fields)
        mirroredBytes += field.Size;
    EXPECT_EQ(mirroredBytes, sizeof(CBTPushConstants))
        << "CBTPushConstants has a field this test does not mirror; add it here and to cbt_layout.glsl";
    // CBTKernelSet declares the push range as sizeof(CBTPushConstants); the kernels must read no more.
    EXPECT_EQ(stage.Pcr[0].Size, sizeof(CBTPushConstants)) << blob << ": the push range differs from the C++ struct";
    EXPECT_EQ(block.Size, sizeof(CBTPushConstants)) << blob << ": the GLSL block size differs from the C++ struct";
    ASSERT_EQ(block.Members.size(), fields.size()) << blob << ": the GLSL block has a different field count";

    for (size_t fieldIndex = 0; fieldIndex < fields.size(); ++fieldIndex)
    {
        const Member& member = block.Members[fieldIndex];
        const MirroredField& field = fields[fieldIndex];
        EXPECT_EQ(member.Name, field.GlslName)
            << blob << ": GLSL field " << fieldIndex << " is out of the C++ order";
        EXPECT_EQ(member.Offset, field.Offset) << blob << ": " << field.GlslName << " offset";
        EXPECT_EQ(member.Size, field.Size) << blob << ": " << field.GlslName << " size";
        EXPECT_EQ(member.Type.Kind, TypeKind::Scalar) << blob << ": " << field.GlslName << " is not a scalar";
        EXPECT_STREQ(BaseTypeName(member.Type.Base), BaseTypeName(field.Base))
            << blob << ": " << field.GlslName << " type";
    }
}
} // namespace

TEST(CBTPushConstantsMirror, WideHeapKernelsReadEachFieldAtItsCppOffset)
{
    ExpectBlockMirrorsCpp("cbt_kernels.comp.spv");
}

TEST(CBTPushConstantsMirror, NarrowHeapKernelsReadEachFieldAtItsCppOffset)
{
    ExpectBlockMirrorsCpp("cbt_kernels_heap32.comp.spv");
}
