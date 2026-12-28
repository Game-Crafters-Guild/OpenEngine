#include <gtest/gtest.h>
#include "LogCapture.h"
#include "Logger/Logger.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"

#include <atomic>
#include <functional>
#include <latch>
#include <source_location>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

using namespace GameEngine::Rendering;

namespace GameEngine::Rendering
{
// The tests' view of the writer's first-report check.
struct NamedDescriptorWriterTestAccess
{
    static bool IsFirstReport(const std::source_location& site, const ShaderMeta* shader)
    {
        return NamedDescriptorWriter::IsFirstReport(site, shader);
    }
};
} // namespace GameEngine::Rendering

static ShaderMeta MakeSimpleMeta() {
    ShaderMeta m{};
    DescriptorSetMeta s0{}; s0.Set = 0;
    DescriptorBindingMeta ubo{}; ubo.Binding = 0; ubo.Name = "Globals"; ubo.Type = (uint32_t)DescriptorType::UniformBuffer; ubo.Count = 1; ubo.StagesMask = 0x20; // compute
    DescriptorBindingMeta cis{}; cis.Binding = 1; cis.Name = "Albedo"; cis.Type = (uint32_t)DescriptorType::CombinedImageSampler; cis.Count = 1; cis.StagesMask = 0x10; // fragment
    s0.Bindings.push_back(ubo);
    s0.Bindings.push_back(cis);
    m.Sets.push_back(s0);
    return m;
}

TEST(NamedDescriptorWriter, ResolvesBindingsAndFlushes) {
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan;
    auto dev = DeviceFactory::CreateDevice(dd);
    ASSERT_TRUE(dev && dev->Initialize(dd));

    // Create layout from our meta for set 0
    auto meta = MakeSimpleMeta();
    DescriptorSetLayoutDesc layout{};
    for (const auto& s : meta.Sets) if (s.Set == 0) {
        for (const auto& b : s.Bindings) {
            DescriptorBinding db{}; db.binding = b.Binding; db.type = (DescriptorType)b.Type; db.count = b.Count; db.shaderStages = b.StagesMask; db.debugName = b.Name.c_str();
            layout.bindings.push_back(db);
        }
    }
    DescriptorSetDesc ds{}; ds.layout = layout; ds.debugName = "NamedWriterSet"; ds.transient = true;
    DescriptorSetHandle set = dev->CreateDescriptorSet(ds);
    ASSERT_TRUE(set.IsValid());

    // Make dummy resources to bind
    BufferHandle ubo = dev->CreateUploadBuffer(256, "Ubo");
    ASSERT_TRUE(ubo.IsValid());
    TextureDesc td{}; td.width=1; td.height=1; td.format=(uint32_t)TextureFormat::RGBA8_UNORM; td.usage=(uint32_t)TextureUsage::ShaderResource;
    TextureHandle tex = dev->CreateTexture(td); ASSERT_TRUE(tex.IsValid());
    SamplerDesc sd{}; sd.debugName = "Samp"; SamplerHandle samp = dev->CreateSampler(sd); ASSERT_TRUE(samp.IsValid());

    NamedDescriptorWriter writer(dev.get(), set, meta, /*setIndex*/0);
    ASSERT_TRUE(writer.Has("Globals"));
    ASSERT_TRUE(writer.Has("Albedo"));
    ASSERT_FALSE(writer.Has("Nonexistent"));

    writer.AddUniformBuffer("Globals", ubo, 0, 256)
          .AddCombinedImageSampler("Albedo", tex, samp)
          .Flush();

    // Cleanup
    dev->DestroyDescriptorSet(set);
    dev->DestroySampler(samp);
    dev->DestroyTexture(tex);
    dev->DestroyBuffer(ubo);

    SUCCEED();
}


namespace {

// The shape of the DDGI skinning kernel's set 0: a block's reflected name is its instance name.
ShaderMeta MakeSkinMeta() {
    ShaderMeta m{};
    m.SourceName = "Shaders/probe_skin.shaderpkg";
    DescriptorSetMeta s0{}; s0.Set = 0;
    DescriptorBindingMeta params{}; params.Binding = 0; params.Name = "SkinParams"; params.Type = ShaderMetaBindingType::kUniformBuffer;
    DescriptorBindingMeta palette{}; palette.Binding = 1; palette.Name = "BonePaletteAtlas"; palette.Type = ShaderMetaBindingType::kStorageBuffer;
    s0.Bindings = {params, palette};
    m.Sets.push_back(s0);
    return m;
}

// The error lines that one call logs.
std::vector<std::string> ErrorLinesOf(const std::function<void()>& call) {
    std::vector<std::string> errors;
    {
        GameEngine::TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        call();
    }
    return errors;
}

} // namespace

// Where asserts are compiled in (Debug, DebugFast), a report stops the process after its error line.
// Release logs the error once for each call site and shader, and drops the write.

// An Add whose name the set does not declare names the shader, the name, the declared names and the fix.
TEST(NamedDescriptorWriter, AddOfAnUndeclaredNameReportsIt) {
    const ShaderMeta meta = MakeSkinMeta();
#ifdef NDEBUG
    const std::vector<std::string> errors = ErrorLinesOf([&meta] {
        NamedDescriptorWriter writer(nullptr, {}, meta, 0);
        for (int frame = 0; frame < 2; ++frame)
            writer.AddStorageBuffer("BonePaletteAtlasSSBO", BufferHandle(1, 1), 0, 16);
    });
    ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "has no binding 'BonePaletteAtlasSSBO'"), 1u)
        << "one error for the call site, not one for each call";
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "set 0 of shader 'Shaders/probe_skin.shaderpkg'"), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "The set declares: [SkinParams, BonePaletteAtlas]"), 1u);
#elif GTEST_HAS_DEATH_TEST
    ASSERT_DEATH(
        {
            Logger::Log::Initialize({});
            NamedDescriptorWriter writer(nullptr, {}, meta, 0);
            writer.AddStorageBuffer("BonePaletteAtlasSSBO", BufferHandle(1, 1), 0, 16);
        },
        "set 0 of shader 'Shaders/probe_skin.shaderpkg' has no binding 'BonePaletteAtlasSSBO'.*"
        "The set declares: .SkinParams, BonePaletteAtlas.");
#else
    GTEST_SKIP() << "No death-test support";
#endif
}

// A Flush reports each binding that the set declares and no Add of the writer wrote.
TEST(NamedDescriptorWriter, FlushReportsADeclaredBindingThatNoAddWrote) {
    const ShaderMeta meta = MakeSkinMeta();
#ifdef NDEBUG
    const std::vector<std::string> errors = ErrorLinesOf([&meta] {
        for (int frame = 0; frame < 2; ++frame)
        {
            NamedDescriptorWriter writer(nullptr, {}, meta, 0);
            writer.AddUniformBuffer("SkinParams", BufferHandle(1, 1), 0, 16);
            writer.Flush();
        }
    });
    ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "binding 1 'BonePaletteAtlas' (storage buffer)"), 1u)
        << "one error for the call site, not one for each frame";
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "set 0 of shader 'Shaders/probe_skin.shaderpkg' is flushed"), 1u);
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "SkinParams"), 0u) << "a written binding is not reported";
#elif GTEST_HAS_DEATH_TEST
    ASSERT_DEATH(
        {
            Logger::Log::Initialize({});
            NamedDescriptorWriter writer(nullptr, {}, meta, 0);
            writer.AddUniformBuffer("SkinParams", BufferHandle(1, 1), 0, 16);
            writer.Flush();
        },
        "set 0 of shader 'Shaders/probe_skin.shaderpkg' is flushed with these bindings unwritten: "
        "1 'BonePaletteAtlas' .storage buffer.");
#else
    GTEST_SKIP() << "No death-test support";
#endif
}

// A set that declares a binding above 63, which the writer's masks do not hold, is reported where the writer is made.
TEST(NamedDescriptorWriter, ABindingAboveSixtyThreeIsReported) {
    ShaderMeta meta = MakeSkinMeta();
    DescriptorBindingMeta high{}; high.Binding = 64; high.Name = "uHigh"; high.Type = ShaderMetaBindingType::kStorageImage;
    meta.Sets[0].Bindings.push_back(high);
#ifdef NDEBUG
    const std::vector<std::string> errors = ErrorLinesOf([&meta] { NamedDescriptorWriter writer(nullptr, {}, meta, 0); });
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "declares binding 64 'uHigh' (storage image), above 63"), 1u);
#elif GTEST_HAS_DEATH_TEST
    ASSERT_DEATH(
        {
            Logger::Log::Initialize({});
            NamedDescriptorWriter writer(nullptr, {}, meta, 0);
        },
        "set 0 of shader 'Shaders/probe_skin.shaderpkg' declares binding 64 'uHigh' .storage image., above 63");
#else
    GTEST_SKIP() << "No death-test support";
#endif
}

// A call site reports once for each shader: once more is a log line each frame, and a shared key would let
// one shader's report hide another's.
TEST(NamedDescriptorWriter, ACallSiteReportsOnceForEachShader) {
    const ShaderMeta first{};
    const ShaderMeta second{};
    const std::source_location siteA = std::source_location::current();
    const std::source_location siteB = std::source_location::current();
    EXPECT_TRUE(NamedDescriptorWriterTestAccess::IsFirstReport(siteA, &first));
    EXPECT_FALSE(NamedDescriptorWriterTestAccess::IsFirstReport(siteA, &first)) << "the same site and shader report once";
    EXPECT_TRUE(NamedDescriptorWriterTestAccess::IsFirstReport(siteB, &first)) << "another site reports on its own";
    EXPECT_TRUE(NamedDescriptorWriterTestAccess::IsFirstReport(siteA, &second)) << "another shader at the same site reports on its own";
}

// Writers on several threads that report from one new site and shader at once log once between them.
TEST(NamedDescriptorWriter, ACallSiteReportsOnceAcrossThreads) {
    constexpr int kThreads = 8;
    const ShaderMeta shader{};
    const std::source_location site = std::source_location::current();
    std::latch start(kThreads);
    std::atomic<int> firsts{0};
    std::vector<std::jthread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i)
    {
        threads.emplace_back([&] {
            start.arrive_and_wait();
            if (NamedDescriptorWriterTestAccess::IsFirstReport(site, &shader))
                firsts.fetch_add(1);
        });
    }
    threads.clear();
    EXPECT_EQ(firsts.load(), 1);
}

// A TryAdd miss is the caller's to handle, and a set whose every declared binding is written flushes quietly.
TEST(NamedDescriptorWriter, TryAddMissAndACompleteSetReportNothing) {
    const ShaderMeta meta = MakeSkinMeta();
    const std::vector<std::string> errors = ErrorLinesOf([&meta] {
        Logger::Log::Error("NamedDescriptorWriterTests: the capture is live");
        NamedDescriptorWriter writer(nullptr, {}, meta, 0);
        EXPECT_FALSE(writer.TryAddStorageBuffer("BonePaletteAtlasSSBO", BufferHandle(1, 1), 0, 16));
        writer.AddUniformBuffer("SkinParams", BufferHandle(1, 1), 0, 16)
              .AddStorageBuffer("BonePaletteAtlas", BufferHandle(2, 1), 0, 64)
              .Flush();
    });
    ASSERT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "the capture is live"), 1u);
    EXPECT_EQ(errors.size(), 1u) << errors.back();
}

// The writer reads the meta at each Add, so a temporary meta, const or not, cannot construct one.
static_assert(!std::is_constructible_v<NamedDescriptorWriter, IDevice*, DescriptorSetHandle, ShaderMeta&&, uint32_t>);
static_assert(!std::is_constructible_v<NamedDescriptorWriter, IDevice*, DescriptorSetHandle, const ShaderMeta&&, uint32_t>);
