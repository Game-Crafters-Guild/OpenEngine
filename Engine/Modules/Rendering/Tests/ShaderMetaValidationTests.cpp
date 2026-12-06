#include <gtest/gtest.h>
#include "Memory/AllocationCountScope.h"
#include "Rendering/Materials/Shader/ShaderMetaValidation.h"

using namespace GameEngine::Rendering;

TEST(ShaderMetaValidation, PushConstantLimitExceededIsError) {
    ShaderMeta m{};
    {
        PushConstantRangeMeta pc{};
        pc.Name = "A";
        pc.Size = 96;
        pc.StagesMask = 0;
        pc.Block = {};
        m.PushConstants.push_back(pc);
    }
    {
        PushConstantRangeMeta pc{};
        pc.Name = "B";
        pc.Size = 64;
        pc.StagesMask = 0;
        pc.Block = {};
        m.PushConstants.push_back(pc);
    }
    auto rep = ValidateShaderMeta(m, 128);
    EXPECT_TRUE(rep.HasErrors());
    bool found=false; for (auto& i : rep.Issues) if (i.Code=="PushConstantsTotalBytesExceedLimit") found=true; EXPECT_TRUE(found);
}

namespace {

StageIO MakeIO(uint32_t location, uint32_t component, uint32_t vecSize, const char* name) {
    StageIO io{};
    io.Location = location;
    io.Component = component;
    io.Name = name;
    io.Type.Kind = vecSize > 1 ? TypeKind::Vector : TypeKind::Scalar;
    io.Type.Base = BaseType::UInt;
    io.Type.VecSize = vecSize;
    return io;
}

bool HasDuplicateStageIOIssue(const ValidationReport& rep) {
    for (const auto& i : rep.Issues)
        if (i.Code == "DuplicateStageIOLocation")
            return true;
    return false;
}

} // namespace

// Two narrow variables on disjoint components of one location, as the motion
// varyings share locations 0, 2 and 15. Legal SPIR-V: the interface slot is
// (location, component).
TEST(ShaderMetaValidation, DisjointComponentsOnOneLocationAreNotDuplicates) {
    ShaderMeta m{};
    StageMeta vs{};
    vs.Outputs.push_back(MakeIO(15, 0, 3, "vPosRel"));
    vs.Outputs.push_back(MakeIO(15, 3, 1, "vMotionPrevClipW"));
    m.Stages["vs"] = vs;
    StageMeta fs{};
    fs.Inputs.push_back(MakeIO(15, 0, 3, "vPosRel"));
    fs.Inputs.push_back(MakeIO(15, 3, 1, "vMotionPrevClipW"));
    m.Stages["fs"] = fs;

    const auto rep = ValidateShaderMeta(m);
    EXPECT_FALSE(HasDuplicateStageIOIssue(rep));
    EXPECT_FALSE(rep.HasErrors());
}

TEST(ShaderMetaValidation, SameLocationAndComponentIsStillDuplicate) {
    ShaderMeta m{};
    StageMeta fs{};
    fs.Inputs.push_back(MakeIO(14, 0, 1, "a"));
    fs.Inputs.push_back(MakeIO(14, 0, 1, "b"));
    m.Stages["fs"] = fs;

    const auto rep = ValidateShaderMeta(m);
    EXPECT_TRUE(HasDuplicateStageIOIssue(rep));
}

// A wide variable covers the components a narrow one would sit in, so packing
// behind it overlaps even though the component indices differ.
TEST(ShaderMetaValidation, OverlappingComponentSpansAreDuplicates) {
    ShaderMeta m{};
    StageMeta vs{};
    vs.Outputs.push_back(MakeIO(3, 0, 3, "vNormalWS"));
    vs.Outputs.push_back(MakeIO(3, 1, 1, "vPacked"));
    m.Stages["vs"] = vs;

    const auto rep = ValidateShaderMeta(m);
    EXPECT_TRUE(HasDuplicateStageIOIssue(rep));
}

// Id 7 is between the two uses of id 5. The check reports only the second use of 5.
TEST(ShaderMetaValidation, DuplicateSpecConstantIdIsError) {
    ShaderMeta meta{};
    meta.SpecConstants.push_back(SpecConstantMeta{ 5, "SC5", TypeDesc{}, std::nullopt });
    meta.SpecConstants.push_back(SpecConstantMeta{ 7, "SC7", TypeDesc{}, std::nullopt });
    meta.SpecConstants.push_back(SpecConstantMeta{ 5, "SC5_dup", TypeDesc{}, std::nullopt });
    const auto report = ValidateShaderMeta(meta);
    EXPECT_TRUE(report.HasErrors());
    ASSERT_EQ(report.Issues.size(), 1u);
    EXPECT_EQ(report.Issues[0].Code, "DuplicateSpecConstantId");
    EXPECT_EQ(report.Issues[0].Message, "Duplicate specialization constant id: 5");
}

namespace {

// A vertex stage and a fragment stage with the interface of a lit surface: 32 variables,
// no direction with more than 10 locations, and one location that holds two packed variables.
ShaderMeta MakeLitSurfaceInterface() {
    ShaderMeta meta{};
    StageMeta vs{};
    StageMeta fs{};
    for (uint32_t location = 0; location < 6; ++location)
        vs.Inputs.push_back(MakeIO(location, 0, 4, "attribute"));
    for (uint32_t location = 0; location < 10; ++location) {
        vs.Outputs.push_back(MakeIO(location, 0, 3, "varying"));
        fs.Inputs.push_back(MakeIO(location, 0, 3, "varying"));
    }
    vs.Outputs.push_back(MakeIO(9, 3, 1, "packed"));
    fs.Inputs.push_back(MakeIO(9, 3, 1, "packed"));
    for (uint32_t location = 0; location < 4; ++location)
        fs.Outputs.push_back(MakeIO(location, 0, 4, "target"));
    meta.Stages["vs"] = vs;
    meta.Stages["fs"] = fs;
    return meta;
}

} // namespace

TEST(ShaderMetaValidation, ValidatingAStageInterfaceRequestsNoMemory) {
    const ShaderMeta meta = MakeLitSurfaceInterface();
    std::uint64_t requests = 0;
    {
        const GameEngine::Memory::AllocationCountScope count(GameEngine::Memory::CountWindow::ThisThread);
        const ValidationReport report = ValidateShaderMeta(meta);
        requests = count.Count();
        EXPECT_TRUE(report.Issues.empty());
    }
    EXPECT_EQ(requests, 0u) << requests << " requests to validate two stages with 32 interface variables";
}

// A stage with 20 claimed locations, one of them at location 40, still reports its
// duplicate with the text a shader author reads.
TEST(ShaderMetaValidation, ADuplicatePastSixteenClaimedLocationsIsReported) {
    ShaderMeta meta{};
    StageMeta fs{};
    for (uint32_t location = 0; location < 19; ++location)
        fs.Inputs.push_back(MakeIO(location, 0, 4, "varying"));
    fs.Inputs.push_back(MakeIO(40, 0, 1, "a"));
    fs.Inputs.push_back(MakeIO(40, 0, 1, "b"));
    meta.Stages["fs"] = fs;

    const auto report = ValidateShaderMeta(meta);
    ASSERT_EQ(report.Issues.size(), 1u);
    EXPECT_EQ(report.Issues[0].Code, "DuplicateStageIOLocation");
    EXPECT_EQ(report.Issues[0].Message, "fs: duplicate input location 40 component 0");
}

