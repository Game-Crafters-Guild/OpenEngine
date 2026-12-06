#include <gtest/gtest.h>
#include "LogCapture.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Core/Device.h"

#include "ScopedEnvVar.h"

#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine::Rendering;

// Where asserts are compiled in (Debug, DebugFast), a descriptor check that fails stops the process.
// Release keeps the rest of the check: it logs one error line and drops the write.
// Release checks a write against its set layout only on a device made with enableDescriptorValidation.

namespace {

using GameEngine::Rendering::Tests::ScopedEnvVar;

#ifdef NDEBUG
// The error lines that one call logs.
std::vector<std::string> ErrorLinesOf(const std::function<void()>& call)
{
    std::vector<std::string> errors;
    {
        GameEngine::TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        call();
    } // The capture flushes the log when it ends.
    return errors;
}

// The VkWriteDescriptorSet reports of the validation layer. A refused write adds none.
uint64_t WriteDescriptorSetReports(const IDevice& device)
{
    uint64_t reports = 0;
    for (const ValidationVuidStat& stat : device.GetValidationStats().Vuids)
    {
        if (stat.Vuid.starts_with("VUID-VkWriteDescriptorSet"))
            reports += stat.Count;
    }
    return reports;
}
#endif

} // namespace

// The two tests below write on the pool path, through vkUpdateDescriptorSets. Where the validation layer runs,
// it reports a write that lands there; the descriptor-buffer path writes no VkWriteDescriptorSet.
TEST(DescriptorValidation, TypeMismatchIsCaught) {
    ScopedEnvVar legacyPath("GE_VK_USE_DESCRIPTOR_BUFFER", "0");
    ScopedEnvVar validationAssert("GE_VK_VALIDATION_ASSERT", "0");
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan; dd.enableDescriptorValidation = true; dd.enableDebugLayer = true;
    auto dev = DeviceFactory::CreateDevice(dd);
    ASSERT_TRUE(dev && dev->Initialize(dd));
    ASSERT_FALSE(dev->IsDescriptorBufferEnabled())
        << "GE_VK_USE_DESCRIPTOR_BUFFER=0 did not take effect; the validation layer would not see the write";

    // Layout: binding0 = UniformBuffer[1]
    DescriptorSetLayoutDesc layout{};
    DescriptorBinding b{}; b.binding = 0; b.type = DescriptorType::UniformBuffer; b.count = 1; b.shaderStages = 0x20;
    layout.bindings.push_back(b);
    DescriptorSetDesc ds{}; ds.layout = layout; ds.debugName = "NegDS"; ds.transient = true;
    auto set = dev->CreateDescriptorSet(ds);
    ASSERT_TRUE(set.IsValid());

    // Create a texture to misuse as UBO
    TextureDesc td{}; td.width = 1; td.height = 1; td.format = (uint32_t)TextureFormat::RGBA8_UNORM; td.usage = (uint32_t)TextureUsage::ShaderResource; td.debugName = "NegTex";
    auto tex = dev->CreateTexture(td); ASSERT_TRUE(tex.IsValid());

#ifdef NDEBUG
    dev->ResetValidationStats();
    const std::vector<std::string> errors = ErrorLinesOf([&dev, set, tex] { dev->UpdateImageBinding(set, 0, tex); });
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "Descriptor type mismatch for binding 0"), 1u);
    if (dev->GetValidationStats().Enabled)
        EXPECT_EQ(WriteDescriptorSetReports(*dev), 0u) << "the refused write reached vkUpdateDescriptorSets";
#elif GTEST_HAS_DEATH_TEST
    ASSERT_DEATH({ dev->UpdateImageBinding(set, 0, tex); }, "type mismatch");
#else
    GTEST_SKIP() << "No death-test support";
#endif

    dev->DestroyTexture(tex);
    dev->DestroyDescriptorSet(set);
}

TEST(DescriptorValidation, ArrayOverflowIsCaught) {
    ScopedEnvVar legacyPath("GE_VK_USE_DESCRIPTOR_BUFFER", "0");
    ScopedEnvVar validationAssert("GE_VK_VALIDATION_ASSERT", "0");
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan; dd.enableDescriptorValidation = true; dd.enableDebugLayer = true;
    auto dev = DeviceFactory::CreateDevice(dd);
    ASSERT_TRUE(dev && dev->Initialize(dd));
    ASSERT_FALSE(dev->IsDescriptorBufferEnabled())
        << "GE_VK_USE_DESCRIPTOR_BUFFER=0 did not take effect; the validation layer would not see the write";

    // Layout: binding0 = Sampler[1]
    DescriptorSetLayoutDesc layout{};
    DescriptorBinding b{}; b.binding = 0; b.type = DescriptorType::Sampler; b.count = 1; b.shaderStages = 0x10;
    layout.bindings.push_back(b);
    DescriptorSetDesc ds{}; ds.layout = layout; ds.debugName = "NegDS2"; ds.transient = true;
    auto set = dev->CreateDescriptorSet(ds);
    ASSERT_TRUE(set.IsValid());

    SamplerDesc sd{}; sd.debugName = "NegSamp"; auto s = dev->CreateSampler(sd); ASSERT_TRUE(s.IsValid());

    // Try to write 2 samplers into count=1
#ifdef NDEBUG
    dev->ResetValidationStats();
    const std::vector<std::string> errors =
        ErrorLinesOf([&dev, set, s] { dev->UpdateSamplers(set, 0, std::vector<SamplerHandle>{s, s}); });
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "Descriptor write exceeds binding array count"), 1u);
    if (dev->GetValidationStats().Enabled)
        EXPECT_EQ(WriteDescriptorSetReports(*dev), 0u) << "the refused write reached vkUpdateDescriptorSets";
#elif GTEST_HAS_DEATH_TEST
    ASSERT_DEATH({ dev->UpdateSamplers(set, 0, std::vector<SamplerHandle>{s, s}); }, "array bounds");
#else
    GTEST_SKIP() << "No death-test support";
#endif

    dev->DestroySampler(s);
    dev->DestroyDescriptorSet(set);
}

// --- Unresolvable handles in a descriptor write ------------------------------
//
// A SamplerHandle stays IsValid() forever — it is a plain id, and nothing
// re-stamps it when the VkDevice that owned the sampler dies. GetVkSampler then
// resolves it to VK_NULL_HANDLE, and a COMBINED_IMAGE_SAMPLER write carrying a
// null sampler is a VU violation the ICD does not tolerate: the NVIDIA driver
// dereferences the sampler object inside vkUpdateDescriptorSets and takes an
// access violation. That is a crash, not a validation message, so the write has
// to be dropped before it is submitted.
//
// These run on the LEGACY descriptor-pool path on purpose. The descriptor-buffer
// path already refuses a null handle in WriteDescriptorBufferUpdate, so a
// DB-enabled device would pass these vacuously — hence the explicit
// GE_VK_USE_DESCRIPTOR_BUFFER=0 and the IsDescriptorBufferEnabled() assertion.

namespace {

// A handle that was never issued by this process's SamplerManager: IsValid() is
// true (it is not the invalid sentinel) but it resolves to no live sampler.
// Same observable state a cached handle reaches after its device is rebuilt,
// without needing to lose a device to get there.
constexpr uint64_t kUnissuedHandleId = 0x0BADC0DEull;

// The legacy descriptor path is the CALLER's scope, not this function's, so
// GE_VK_USE_DESCRIPTOR_BUFFER=0 cannot outlive a failed assertion and silently
// move every later device off descriptor buffers. Each caller asserts on
// IsDescriptorBufferEnabled(), so forgetting the scope fails loudly.
std::unique_ptr<IDevice> MakeHeadlessDevice(bool descriptorValidation)
{
    // Deliberately unscoped: every device in this process wants headless mode.
    GameEngine::Rendering::Tests::SetEnvVar("GE_HEADLESS_TEST", "1");
    DeviceDesc dd{};
    dd.preferredAPI = GraphicsAPI::Vulkan;
    dd.enableDescriptorValidation = descriptorValidation;
    auto dev = DeviceFactory::CreateDevice(dd);
    if (!dev || !dev->Initialize(dd))
        return nullptr;
    return dev;
}

} // namespace

TEST(DescriptorNullHandleGuard, StaleSamplerInCombinedImageSamplerWriteIsDroppedNotSubmitted)
{
    ScopedEnvVar legacyPath("GE_VK_USE_DESCRIPTOR_BUFFER", "0");
    auto dev = MakeHeadlessDevice(/*descriptorValidation=*/false);
    if (!dev)
        GTEST_SKIP() << "no Vulkan device available";
    // Instrument check: a descriptor-buffer device would exercise a different,
    // already-guarded write path and prove nothing here.
    ASSERT_FALSE(dev->IsDescriptorBufferEnabled())
        << "GE_VK_USE_DESCRIPTOR_BUFFER=0 did not take effect; this test would be vacuous";

    DescriptorSetLayoutDesc layout{};
    DescriptorBinding b{};
    b.binding = 0;
    b.type = DescriptorType::CombinedImageSampler;
    b.count = 1;
    b.shaderStages = 0x10;
    layout.bindings.push_back(b);
    layout.debugName = "NullSamplerGuardLayout";

    DescriptorSetDesc dsDesc{};
    dsDesc.layout = layout;
    dsDesc.debugName = "NullSamplerGuardDS";
    dsDesc.transient = true;
    auto set = dev->CreateDescriptorSet(dsDesc);
    ASSERT_TRUE(set.IsValid());

    TextureDesc td{};
    td.width = 1;
    td.height = 1;
    td.format = (uint32_t)TextureFormat::RGBA8_UNORM;
    td.usage = (uint32_t)TextureUsage::ShaderResource;
    td.debugName = "NullSamplerGuardTex";
    auto tex = dev->CreateTexture(td);
    ASSERT_TRUE(tex.IsValid());

    const SamplerHandle stale{kUnissuedHandleId};
    ASSERT_TRUE(stale.IsValid()) << "the whole point: a dead handle still reports valid";

    // Before the guard this faulted inside nvoglv64 with a read of NULL+0xF0 and
    // took the process with it. Surviving the call IS the assertion.
    dev->UpdateCombinedImageSamplerBinding(set, /*binding=*/0, tex, stale);

    // A real sampler through the same path must still land, so the guard cannot
    // be passing by refusing everything.
    SamplerDesc sd{};
    sd.debugName = "NullSamplerGuardSampler";
    auto live = dev->CreateSampler(sd);
    ASSERT_TRUE(live.IsValid());
    dev->UpdateCombinedImageSamplerBinding(set, /*binding=*/0, tex, live);

    dev->DestroySampler(live);
    dev->DestroyTexture(tex);
    dev->DestroyDescriptorSet(set);
    dev->Shutdown();
}

TEST(DescriptorNullHandleGuard, StaleSamplerInSamplerOnlyWriteIsDroppedNotSubmitted)
{
    ScopedEnvVar legacyPath("GE_VK_USE_DESCRIPTOR_BUFFER", "0");
    auto dev = MakeHeadlessDevice(/*descriptorValidation=*/false);
    if (!dev)
        GTEST_SKIP() << "no Vulkan device available";
    ASSERT_FALSE(dev->IsDescriptorBufferEnabled())
        << "GE_VK_USE_DESCRIPTOR_BUFFER=0 did not take effect; this test would be vacuous";

    DescriptorSetLayoutDesc layout{};
    DescriptorBinding b{};
    b.binding = 0;
    b.type = DescriptorType::Sampler;
    b.count = 1;
    b.shaderStages = 0x10;
    layout.bindings.push_back(b);
    layout.debugName = "NullSamplerOnlyGuardLayout";

    DescriptorSetDesc dsDesc{};
    dsDesc.layout = layout;
    dsDesc.debugName = "NullSamplerOnlyGuardDS";
    dsDesc.transient = true;
    auto set = dev->CreateDescriptorSet(dsDesc);
    ASSERT_TRUE(set.IsValid());

    const SamplerHandle stale{kUnissuedHandleId};
    dev->UpdateSamplers(set, /*binding=*/0, std::vector<SamplerHandle>{stale});

    SamplerDesc sd{};
    sd.debugName = "NullSamplerOnlyGuardSampler";
    auto live = dev->CreateSampler(sd);
    ASSERT_TRUE(live.IsValid());
    dev->UpdateSamplers(set, /*binding=*/0, std::vector<SamplerHandle>{live});

    dev->DestroySampler(live);
    dev->DestroyDescriptorSet(set);
    dev->Shutdown();
}

// --- Layout checks read the recorded layout in place ------------------------
// A write with no elements runs the whole layout check (binding, type, array
// bounds) and writes nothing, so the allocations it makes are the check's own.

namespace {

DescriptorSetLayoutDesc OneUniformBufferLayout()
{
    DescriptorSetLayoutDesc layout{};
    layout.bindings.push_back({.binding = 0, .type = DescriptorType::UniformBuffer, .shaderStages = kShaderStageCompute});
    layout.debugName = "LayoutCheckInPlace";
    return layout;
}

DescriptorSetUpdate EmptyWrite(DescriptorType type)
{
    DescriptorSetUpdate update{};
    update.binding = 0;
    update.type = type;
    return update;
}

// The parameter is DescriptorSetDesc::transient.
class DescriptorLayoutCheckTest : public ::testing::TestWithParam<bool>
{
  protected:
    void SetUp() override
    {
        m_Device = MakeHeadlessDevice(/*descriptorValidation=*/true);
        if (!m_Device)
            GTEST_SKIP() << "no Vulkan device available";
        DescriptorSetDesc desc{};
        desc.layout = OneUniformBufferLayout();
        desc.debugName = "LayoutCheckSet";
        desc.transient = GetParam();
        m_Set = m_Device->CreateDescriptorSet(desc);
        ASSERT_TRUE(m_Set.IsValid());
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->DestroyDescriptorSet(m_Set);
        m_Device->Shutdown();
    }

    std::unique_ptr<IDevice> m_Device;
    DescriptorSetHandle m_Set;
};

std::string SetLifetimeName(const ::testing::TestParamInfo<bool>& info)
{
    return info.param ? "Transient" : "Persistent";
}

} // namespace

TEST_P(DescriptorLayoutCheckTest, CheckedWritesAllocateNothing)
{
    constexpr int kWrites = 64;
    const DescriptorSetUpdate write = EmptyWrite(DescriptorType::UniformBuffer);
    const GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
    for (int i = 0; i < kWrites; ++i)
        m_Device->UpdateDescriptorSet(m_Set, write);
    EXPECT_EQ(scope.Count(), 0u);
}

TEST_P(DescriptorLayoutCheckTest, MismatchedWriteIsStillCaught)
{
    const DescriptorSetUpdate write = EmptyWrite(DescriptorType::StorageBuffer);
#ifdef NDEBUG
    const std::vector<std::string> errors =
        ErrorLinesOf([this, &write] { m_Device->UpdateDescriptorSet(m_Set, write); });
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(errors, "Descriptor type mismatch for binding 0"), 1u);
#else
    // The child process makes its own device: a forked copy of this one is not safe to use.
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    EXPECT_DEATH(m_Device->UpdateDescriptorSet(m_Set, write), "type mismatch");
#endif
}

INSTANTIATE_TEST_SUITE_P(SetLifetimes, DescriptorLayoutCheckTest, ::testing::Bool(), SetLifetimeName);

// The batch refuses an acceleration structure for a pool set and names the single update. A set with an
// acceleration-structure binding needs ray query, so the set here has a uniform buffer: the refusal comes first.
TEST(DescriptorBatchRefusal, AccelerationStructureUpdateNamesTheSingleUpdate)
{
    ScopedEnvVar legacyPath("GE_VK_USE_DESCRIPTOR_BUFFER", "0");
#ifndef NDEBUG
    GTEST_FLAG_SET(death_test_style, "threadsafe");
#endif
    auto dev = MakeHeadlessDevice(/*descriptorValidation=*/false);
    if (!dev)
        GTEST_SKIP() << "no Vulkan device available";
    ASSERT_FALSE(dev->IsDescriptorBufferEnabled())
        << "GE_VK_USE_DESCRIPTOR_BUFFER=0 did not take effect; the descriptor-buffer path writes the type";

    DescriptorSetDesc desc{};
    desc.layout = OneUniformBufferLayout();
    desc.debugName = "BatchRefusalSet";
    desc.transient = true;
    const DescriptorSetHandle set = dev->CreateDescriptorSet(desc);
    ASSERT_TRUE(set.IsValid());
    DescriptorSetUpdate update = EmptyWrite(DescriptorType::AccelerationStructure);
    update.accelerationStructures.push_back(TlasSlotHandle(1, 1));
#ifdef NDEBUG
    const std::vector<std::string> errors =
        ErrorLinesOf([&dev, set, &update] { dev->UpdateDescriptorSetBatch(set, std::span(&update, 1)); });
    EXPECT_EQ(GameEngine::TestLog::CountLinesContaining(
                  errors, "UpdateDescriptorSetBatch does not write acceleration structures (binding 0); "
                          "write them with UpdateDescriptorSet"),
              1u);
#else
    EXPECT_DEATH(dev->UpdateDescriptorSetBatch(set, std::span(&update, 1)),
                 "write acceleration structures with UpdateDescriptorSet");
#endif

    dev->DestroyDescriptorSet(set);
    dev->Shutdown();
}
