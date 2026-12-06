#include "AllocationCountSkip.h"
#include "Engine/Rendering/Pipeline/Nodes/PipelineNodeUtils.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "SharedHeadlessDevice.h"
#include "TestEnvVar.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <ostream>
#include <vector>

namespace GameEngine::Rendering
{
// Prints a write's fields, so a failed comparison shows them instead of a byte dump.
static void PrintTo(const DescriptorWrite& write, std::ostream* out)
{
    *out << "{binding " << write.Binding << ", element " << write.ArrayElement << ", type "
         << static_cast<int>(write.Type) << ", buffer " << write.Buffer.id << ", offset " << write.Offset << ", range "
         << write.Range << ", texture " << write.Texture.id << ", view " << write.View.id << ", sampler "
         << write.Sampler.id << "}";
}
} // namespace GameEngine::Rendering

using namespace GameEngine::Rendering;
using GameEngine::Engine::Renderer::Pipeline::Nodes::Detail::CollectSet0PlaceholderWrites;
using GameEngine::Engine::Renderer::Pipeline::Nodes::Detail::DefaultFillUnwrittenSet0Bindings;
using GameEngine::Engine::Renderer::Pipeline::Nodes::Detail::kSet0InlineBindings;
using GameEngine::Engine::Renderer::Pipeline::Nodes::Detail::WrittenSet0Bindings;

namespace
{
DescriptorBinding ComputeBinding(uint32_t binding, DescriptorType type)
{
    DescriptorBinding layoutBinding{};
    layoutBinding.binding = binding;
    layoutBinding.type = type;
    layoutBinding.count = 1;
    layoutBinding.shaderStages = kShaderStageCompute;
    return layoutBinding;
}

WrittenSet0Bindings Written(std::initializer_list<uint32_t> bindings)
{
    WrittenSet0Bindings written;
    for (uint32_t binding : bindings)
        written.PushBack(binding);
    return written;
}

// The placeholder fills uniform and storage bindings, so it carries both usages, as RenderServices' own does.
BufferHandle CreatePlaceholderBuffer(IDevice& device, const char* debugName)
{
    BufferDesc desc{};
    desc.size = 256;
    desc.usage = static_cast<uint32_t>(BufferUsage::Uniform | BufferUsage::Storage);
    desc.memoryUsage = BufferMemoryUsage::Upload;
    desc.debugName = debugName;
    return device.CreateBuffer(desc);
}
} // namespace

// The fill skips each binding the pass wrote: a buffer it did not write gets the placeholder, and a
// storage image it did not write is reported, never defaulted.
TEST(Set0DefaultFill, OnlyTheBindingsThePassDidNotWriteAreFilledOrReported)
{
    SharedDeviceReleaseRetirement retirement;
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    DescriptorSetLayoutDesc layout{};
    layout.bindings = {ComputeBinding(0, DescriptorType::UniformBuffer),
                       ComputeBinding(3, DescriptorType::StorageImage),
                       ComputeBinding(5, DescriptorType::StorageBuffer)};
    DescriptorSetDesc setDesc{};
    setDesc.layout = layout;
    setDesc.transient = true;
    setDesc.debugName = "Set0DefaultFill.Set";
    const DescriptorSetHandle set = device->CreateDescriptorSet(setDesc);
    ASSERT_TRUE(set.IsValid());
    const BufferHandle placeholder = CreatePlaceholderBuffer(*device, "Set0DefaultFill.Placeholder");
    ASSERT_TRUE(placeholder.IsValid());
    const ShaderMeta meta{};

    const auto fill = [&](const WrittenSet0Bindings& written, bool& reported)
    {
        return DefaultFillUnwrittenSet0Bindings(device, set, layout, meta, written, placeholder, {}, {},
                                                "Set0DefaultFill", reported);
    };

    bool reported = false;
    EXPECT_FALSE(fill(Written({5, 0, 3}), reported));
    EXPECT_FALSE(reported);

    reported = false;
    EXPECT_TRUE(fill(Written({3, 5}), reported));
    EXPECT_TRUE(reported);

    reported = false;
    EXPECT_FALSE(fill(Written({0, 5}), reported));
    EXPECT_TRUE(reported);

    device->DestroyBuffer(placeholder);
    device->DestroyDescriptorSet(set);
}

// Each placeholder kind gets a write of its binding, its type and its placeholder handles. A storage image, an
// acceleration structure and a kind whose placeholder is invalid go to the missing list instead.
TEST(Set0DefaultFill, EachPlaceholderKindIsWrittenWithItsHandles)
{
    const BufferHandle buffer{11};
    const TextureHandle texture{12};
    const SamplerHandle sampler{13};
    DescriptorSetLayoutDesc layout{};
    layout.bindings = {ComputeBinding(0, DescriptorType::UniformBuffer),
                       ComputeBinding(1, DescriptorType::StorageBuffer),
                       ComputeBinding(2, DescriptorType::CombinedImageSampler),
                       ComputeBinding(3, DescriptorType::Texture),
                       ComputeBinding(4, DescriptorType::Sampler),
                       ComputeBinding(5, DescriptorType::StorageImage),
                       ComputeBinding(6, DescriptorType::AccelerationStructure),
                       ComputeBinding(7, DescriptorType::UniformBuffer)};
    const WrittenSet0Bindings written = Written({7});

    GameEngine::InlineVector<DescriptorWrite, kSet0InlineBindings> writes;
    GameEngine::InlineVector<uint32_t, kSet0InlineBindings> missing;
    CollectSet0PlaceholderWrites(layout, written, buffer, texture, sampler, writes, missing);
    const std::vector<DescriptorWrite> everyKind = {
        {.Binding = 0, .Type = DescriptorType::UniformBuffer, .Buffer = buffer},
        {.Binding = 1, .Type = DescriptorType::StorageBuffer, .Buffer = buffer},
        {.Binding = 2, .Type = DescriptorType::CombinedImageSampler, .Texture = texture, .Sampler = sampler},
        {.Binding = 3, .Type = DescriptorType::Texture, .Texture = texture},
        {.Binding = 4, .Type = DescriptorType::Sampler, .Sampler = sampler}};
    EXPECT_EQ(std::vector<DescriptorWrite>(writes.begin(), writes.end()), everyKind);
    EXPECT_EQ(std::vector<uint32_t>(missing.begin(), missing.end()), (std::vector<uint32_t>{5, 6}));

    writes.Clear();
    missing.Clear();
    CollectSet0PlaceholderWrites(layout, written, buffer, TextureHandle{}, sampler, writes, missing);
    const std::vector<DescriptorWrite> noTexture = {
        {.Binding = 0, .Type = DescriptorType::UniformBuffer, .Buffer = buffer},
        {.Binding = 1, .Type = DescriptorType::StorageBuffer, .Buffer = buffer},
        {.Binding = 4, .Type = DescriptorType::Sampler, .Sampler = sampler}};
    EXPECT_EQ(std::vector<DescriptorWrite>(writes.begin(), writes.end()), noTexture);
    EXPECT_EQ(std::vector<uint32_t>(missing.begin(), missing.end()), (std::vector<uint32_t>{2, 3, 5, 6}));
}

namespace
{
constexpr int kWarmupFills = 1;
constexpr int kMeasuredFills = 16;

// Fills every placeholder kind on `device` after one fill that logs, and counts this thread's heap allocations.
void MeasureSteadyFills(IDevice& device, uint64_t& measuredAllocations)
{
    DescriptorSetLayoutDesc layout{};
    layout.bindings = {ComputeBinding(0, DescriptorType::UniformBuffer),
                       ComputeBinding(1, DescriptorType::StorageBuffer),
                       ComputeBinding(2, DescriptorType::CombinedImageSampler),
                       ComputeBinding(3, DescriptorType::Texture),
                       ComputeBinding(4, DescriptorType::Sampler),
                       ComputeBinding(5, DescriptorType::StorageImage)};
    // Names longer than a short string's inline capacity, as reflected pass inputs are.
    ShaderMeta meta{};
    DescriptorSetMeta set0Meta{};
    for (const DescriptorBinding& binding : layout.bindings)
    {
        DescriptorBindingMeta bindingMeta{};
        bindingMeta.Binding = binding.binding;
        bindingMeta.Name = "uUnwiredPassInput" + std::to_string(binding.binding);
        set0Meta.Bindings.push_back(bindingMeta);
    }
    meta.Sets.push_back(set0Meta);

    DescriptorSetDesc setDesc{};
    setDesc.layout = layout;
    setDesc.transient = true;
    setDesc.debugName = "Set0DefaultFill.SteadySet";
    const DescriptorSetHandle set = device.CreateDescriptorSet(setDesc);
    ASSERT_TRUE(set.IsValid());
    const BufferHandle placeholder = CreatePlaceholderBuffer(device, "Set0DefaultFill.SteadyPlaceholder");
    ASSERT_TRUE(placeholder.IsValid());
    TextureDesc textureDesc{};
    textureDesc.width = textureDesc.height = 1;
    textureDesc.depth = textureDesc.arrayLayers = textureDesc.sampleCount = textureDesc.mipLevels = 1;
    textureDesc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    textureDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    const TextureHandle texture = device.CreateTexture(textureDesc);
    ASSERT_TRUE(texture.IsValid());
    const SamplerHandle sampler = device.CreateSampler(SamplerDesc::PointClamp());
    ASSERT_TRUE(sampler.IsValid());

    const WrittenSet0Bindings written{};
    bool reported = false;
    measuredAllocations = 0;
    for (int fill = 0; fill < kWarmupFills + kMeasuredFills; ++fill)
    {
        uint64_t allocations = 0;
        {
            GameEngine::Memory::AllocationCountScope count(GameEngine::Memory::CountWindow::ThisThread);
            EXPECT_TRUE(DefaultFillUnwrittenSet0Bindings(&device, set, layout, meta, written, placeholder, texture,
                                                         sampler, "Set0DefaultFill", reported));
            allocations = count.Count();
        }
        if (fill >= kWarmupFills)
            measuredAllocations += allocations;
    }
    EXPECT_TRUE(reported);

    device.DestroySampler(sampler);
    device.DestroyTexture(texture);
    device.DestroyBuffer(placeholder);
    device.DestroyDescriptorSet(set);
}
} // namespace

// A pass runs the fill on every frame. On the descriptor-buffer path, a steady fill of every placeholder kind takes
// nothing from the heap.
TEST(Set0DefaultFill, ASteadyFillAllocatesNothingOnTheDescriptorBufferPath)
{
    SharedDeviceReleaseRetirement retirement;
    IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    if (!device->IsDescriptorBufferEnabled())
        GTEST_SKIP() << "The device writes descriptors through pools; the pool-path test covers it";

    uint64_t measuredAllocations = 0;
    ASSERT_NO_FATAL_FAILURE(MeasureSteadyFills(*device, measuredAllocations));
    const std::string_view why = GameEngine::Rendering::Testing::EngineAllocationCountSkipReason(*device);
    if (!why.empty())
        GTEST_SKIP() << why;
    EXPECT_EQ(measuredAllocations, 0u) << "over " << kMeasuredFills << " fills";
}

// On the pool path, the device's batch update writes its lists into the thread's scratch. The test's own device reads
// the switch at creation.
TEST(Set0DefaultFill, ASteadyFillAllocatesAtMostOneScratchBlockOnThePoolPath)
{
    const GameEngine::Testing::ScopedEnvVar poolPath("GE_VK_USE_DESCRIPTOR_BUFFER", "0");
    const std::unique_ptr<IDevice> device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_FALSE(device->IsDescriptorBufferEnabled()) << "GE_VK_USE_DESCRIPTOR_BUFFER=0 did not take effect";

    uint64_t measuredAllocations = 0;
    ASSERT_NO_FATAL_FAILURE(MeasureSteadyFills(*device, measuredAllocations));
    const std::string_view why = GameEngine::Rendering::Testing::EngineAllocationCountSkipReason(*device);
    device->Shutdown();
    if (!why.empty())
        GTEST_SKIP() << why;
    // A steady fill asks the heap for nothing. One request is allowed: the thread's scratch arena can release its
    // retained block at a 64th outermost close and take a new one.
    EXPECT_LE(measuredAllocations, 1u) << "over " << kMeasuredFills << " fills";
}
