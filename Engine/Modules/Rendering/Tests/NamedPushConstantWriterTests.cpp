#include <gtest/gtest.h>
#include <cstring>
#include <span>
#include <string>
#include "Memory/AllocationCountScope.h"
#include "Rendering/Core/NamedPushConstantWriter.h"

using namespace GameEngine::Rendering;

static float ReadF32(std::span<const uint8_t> buf, size_t off)
{
    float v = 0.0f; std::memcpy(&v, buf.data() + off, sizeof(float)); return v;
}
static int32_t ReadI32(std::span<const uint8_t> buf, size_t off)
{
    int32_t v = 0; std::memcpy(&v, buf.data() + off, sizeof(int32_t)); return v;
}

// Helper: build a 4-byte scalar Member with the modern Member layout.
static Member MakeScalarMember(const char* name, uint32_t offset, BaseType base = BaseType::Float)
{
    Member m{};
    m.Name = name;
    m.Type.Kind = TypeKind::Scalar;
    m.Type.Base = base;
    m.Offset = offset;
    m.Size = 4;
    return m;
}

TEST(NamedPushConstantWriter, BloomThreshold_PC_PacksMembersByName)
{
    ShaderMeta meta{};
    PushConstantRangeMeta range{};
    range.Id = 0;
    range.Name = "PC";
    range.Size = 16;
    range.StagesMask = (1u << 1); // fragment (abstract stage mask)
    range.Block.Size = 16;
    range.Block.Members = {
        MakeScalarMember("threshold", 0),
        MakeScalarMember("knee", 4),
        MakeScalarMember("intensity", 8),
    };
    meta.PushConstants.push_back(range);

    NamedPushConstantWriter w(meta, std::string("PC"));
    ASSERT_TRUE(w.IsValid());
    EXPECT_EQ(w.GetRangeSize(), 16u);

    // Schema: threshold (f32 @0), knee (f32 @4), intensity (f32 @8)
    EXPECT_TRUE(w.Add("threshold", 1.25f));
    EXPECT_TRUE(w.Add("knee", 0.5f));
    EXPECT_TRUE(w.Add("intensity", 0.75f));

    const auto& buf = w.GetBuffer();
    ASSERT_EQ(buf.size(), 16u);
    EXPECT_FLOAT_EQ(ReadF32(buf, 0), 1.25f);
    EXPECT_FLOAT_EQ(ReadF32(buf, 4), 0.5f);
    EXPECT_FLOAT_EQ(ReadF32(buf, 8), 0.75f);
}

TEST(NamedPushConstantWriter, TonemapPC_PacksMembersByName)
{
    ShaderMeta meta{};
    PushConstantRangeMeta range{};
    range.Id = 0;
    range.Name = "TonemapPC";
    range.Size = 16;
    range.StagesMask = (1u << 1); // fragment (abstract stage mask)
    range.Block.Size = 16;
    range.Block.Members = {
        MakeScalarMember("exposure", 0, BaseType::Float),
        MakeScalarMember("outEncoding", 4, BaseType::Int),
        MakeScalarMember("ditherMode", 8, BaseType::Int),
    };
    meta.PushConstants.push_back(range);

    NamedPushConstantWriter w(meta, std::string("TonemapPC"));
    ASSERT_TRUE(w.IsValid());
    // Block size is 16 in metadata (3 scalars with 4B alignment; last padded)
    EXPECT_EQ(w.GetRangeSize(), 16u);

    // Schema: exposure (f32 @0), outEncoding (i32 @4), ditherMode (i32 @8)
    EXPECT_TRUE(w.Add("exposure", 2.0f));
    EXPECT_TRUE(w.Add("outEncoding", 1));
    EXPECT_TRUE(w.Add("ditherMode", 0));

    const auto& buf = w.GetBuffer();
    ASSERT_EQ(buf.size(), 16u);
    EXPECT_FLOAT_EQ(ReadF32(buf, 0), 2.0f);
    EXPECT_EQ(ReadI32(buf, 4), 1);
    EXPECT_EQ(ReadI32(buf, 8), 0);
}

// A program whose range and member names are longer than any small-string buffer.
static ShaderMeta MakeLongNamedMeta()
{
    ShaderMeta meta{};
    PushConstantRangeMeta range{};
    range.Id = 3;
    range.Name = "MotionVectorsPerDrawPushConstantsBlock";
    range.Size = 16;
    range.Block.Size = 16;
    range.Block.Members = {
        MakeScalarMember("instanceSlotIntoTheSharedTransformTable", 0, BaseType::UInt),
        MakeScalarMember("exposure", 4),
    };
    meta.PushConstants.push_back(range);
    return meta;
}

TEST(NamedPushConstantWriter, BuildingAWriterAndSettingMembersByNameRequestsNoMemory)
{
    const ShaderMeta meta = MakeLongNamedMeta();
    std::size_t requests = 0;
    {
        const GameEngine::Memory::AllocationCountScope count(GameEngine::Memory::CountWindow::ThisThread);
        NamedPushConstantWriter byName(meta, meta.PushConstants[0].Name);
        NamedPushConstantWriter byId(meta, 3u);
        const bool written = byName.Add("instanceSlotIntoTheSharedTransformTable", 7u) && byName.Add("exposure", 0.5f) &&
                             byId.Add("instanceSlotIntoTheSharedTransformTable", 9u);
        requests = count.Count();
        ASSERT_TRUE(written);
        EXPECT_EQ(ReadI32(byName.GetBuffer(), 0), 7);
        EXPECT_FLOAT_EQ(ReadF32(byName.GetBuffer(), 4), 0.5f);
        EXPECT_EQ(ReadI32(byId.GetBuffer(), 0), 9);
    }
    EXPECT_EQ(requests, 0u) << requests << " requests for two writers and three members set by name";
}

TEST(NamedPushConstantWriter, AWrongNameWritesNothing)
{
    const ShaderMeta meta = MakeLongNamedMeta();
    NamedPushConstantWriter w(meta, meta.PushConstants[0].Name);
    ASSERT_TRUE(w.IsValid());
    EXPECT_FALSE(w.Add("instanceSlot", 7u));
    EXPECT_FALSE(w.Has("instanceSlot"));
    EXPECT_FALSE(w.GetOffsetAndSize("instanceSlot").has_value());
    EXPECT_EQ(ReadI32(w.GetBuffer(), 0), 0);
    EXPECT_FALSE(NamedPushConstantWriter(meta, std::string("NoSuchRange")).IsValid());
    EXPECT_FALSE(NamedPushConstantWriter(meta, 4u).IsValid());
}

TEST(NamedPushConstantWriter, AMemberWhoseNameStartsWithAnotherMemberGetsItsOwnOffset)
{
    ShaderMeta meta{};
    PushConstantRangeMeta range{};
    range.Name = "PC";
    range.Size = 8;
    range.Block.Size = 8;
    range.Block.Members = { MakeScalarMember("colorBleed", 0), MakeScalarMember("colorBleedOffset", 4) };
    meta.PushConstants.push_back(range);

    NamedPushConstantWriter w(meta, std::string("PC"));
    ASSERT_TRUE(w.Add("colorBleedOffset", 2.0f));
    EXPECT_FLOAT_EQ(ReadF32(w.GetBuffer(), 0), 0.0f);
    EXPECT_FLOAT_EQ(ReadF32(w.GetBuffer(), 4), 2.0f);
}

TEST(NamedPushConstantWriter, AMemberPastTheRangeSizeIsNotWritten)
{
    ShaderMeta meta{};
    PushConstantRangeMeta range{};
    range.Name = "PC";
    range.Size = 8;
    range.Block.Size = 8;
    range.Block.Members = { MakeScalarMember("inside", 4), MakeScalarMember("past", 8) };
    meta.PushConstants.push_back(range);

    NamedPushConstantWriter w(meta, std::string("PC"));
    EXPECT_TRUE(w.Add("inside", 1.0f));
    EXPECT_FALSE(w.Add("past", 1.0f));
    EXPECT_EQ(w.GetBuffer().size(), 8u);
}

// 32 four-byte members fill 128 bytes, the largest range the engine's shaders declare.
static ShaderMeta MakeScalarRangeMeta(uint32_t memberCount)
{
    ShaderMeta meta{};
    PushConstantRangeMeta range{};
    range.Name = "PC";
    range.Size = memberCount * 4;
    range.Block.Size = range.Size;
    for (uint32_t i = 0; i < memberCount; ++i)
        range.Block.Members.push_back(MakeScalarMember(("member" + std::to_string(i)).c_str(), i * 4));
    meta.PushConstants.push_back(range);
    return meta;
}

TEST(NamedPushConstantWriter, ARangeOf128BytesSetMemberByMemberRequestsNoMemory)
{
    const ShaderMeta meta = MakeScalarRangeMeta(32);
    std::size_t requests = 0;
    {
        const GameEngine::Memory::AllocationCountScope count(GameEngine::Memory::CountWindow::ThisThread);
        NamedPushConstantWriter w(meta, meta.PushConstants[0].Name);
        float value = 1.0f;
        for (const Member& member : meta.PushConstants[0].Block.Members)
            EXPECT_TRUE(w.Add(member.Name, value++));
        requests = count.Count();
        EXPECT_FLOAT_EQ(ReadF32(w.GetBuffer(), 124), 32.0f);
    }
    EXPECT_EQ(requests, 0u);
}

TEST(NamedPushConstantWriter, MembersSetOutOfTheReflectedOrderAreEachFound)
{
    const ShaderMeta meta = MakeScalarRangeMeta(8);
    NamedPushConstantWriter w(meta, meta.PushConstants[0].Name);
    EXPECT_TRUE(w.Add("member5", 5.0f));
    EXPECT_TRUE(w.Add("member5", 50.0f));
    EXPECT_TRUE(w.Has("member4"));
    EXPECT_FALSE(w.Add("member8", 8.0f));
    for (int i = 7; i >= 0; --i)
    {
        if (i != 5)
        {
            EXPECT_TRUE(w.Add("member" + std::to_string(i), static_cast<float>(i)));
        }
    }
    EXPECT_EQ(w.GetOffsetAndSize("member7"), (std::pair<uint32_t, uint32_t>{ 28u, 4u }));
    for (uint32_t i = 0; i < 8; ++i)
        EXPECT_FLOAT_EQ(ReadF32(w.GetBuffer(), i * 4), i == 5 ? 50.0f : static_cast<float>(i));
}

TEST(NamedPushConstantWriter, ARangeLargerThan128BytesIsWrittenWhole)
{
    const ShaderMeta meta = MakeScalarRangeMeta(64);
    NamedPushConstantWriter w(meta, meta.PushConstants[0].Name);
    ASSERT_EQ(w.GetBuffer().size(), 256u);
    EXPECT_TRUE(w.Add("member50", 3.0f));
    EXPECT_FLOAT_EQ(ReadF32(w.GetBuffer(), 200), 3.0f);
}

