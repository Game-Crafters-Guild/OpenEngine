#include "AllocationCountSkip.h"
#include "Engine/Rendering/Pipeline/Nodes/PipelineNodeUtils.h"
#include "Memory/AllocationCountScope.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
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
using GameEngine::Engine::Renderer::Pipeline::Nodes::Detail::CompleteSet0Writes;
using GameEngine::Engine::Renderer::Pipeline::Nodes::Detail::kSet0InlineBindings;
using GameEngine::Engine::Renderer::Pipeline::Nodes::Detail::Set0BlackImages;
using GameEngine::Engine::Renderer::Pipeline::Nodes::Detail::Set0Writes;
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

// Completing the writes skips each binding the pass wrote: a buffer it did not write gets the placeholder, and a
// storage image it did not write is reported, never defaulted.
TEST(Set0DefaultFill, OnlyTheBindingsThePassDidNotWriteAreFilledOrReported)
{
    DescriptorSetLayoutDesc layout{};
    layout.bindings = {ComputeBinding(0, DescriptorType::UniformBuffer),
                       ComputeBinding(3, DescriptorType::StorageImage),
                       ComputeBinding(5, DescriptorType::StorageBuffer)};
    const BufferHandle placeholder{21};
    const ShaderMeta meta{};

    // The number of placeholder writes that completing the pass's writes of `written` adds.
    const auto placeholders = [&](std::initializer_list<uint32_t> written, bool& reported)
    {
        Set0Writes writes;
        for (uint32_t binding : written)
            writes.PushBack({.Binding = binding});
        CompleteSet0Writes(layout, meta, writes, placeholder, {}, {}, "Set0DefaultFill", reported);
        return writes.Size() - written.size();
    };

    bool reported = false;
    EXPECT_EQ(placeholders({5, 0, 3}, reported), 0u);
    EXPECT_FALSE(reported);

    reported = false;
    EXPECT_EQ(placeholders({3, 5}, reported), 1u);
    EXPECT_TRUE(reported);

    reported = false;
    EXPECT_EQ(placeholders({0, 5}, reported), 0u);
    EXPECT_TRUE(reported);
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
    CollectSet0PlaceholderWrites(layout, written, buffer, Set0BlackImages{.View2D = texture}, sampler, writes, missing);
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
    CollectSet0PlaceholderWrites(layout, written, buffer, Set0BlackImages{}, sampler, writes, missing);
    const std::vector<DescriptorWrite> noTexture = {
        {.Binding = 0, .Type = DescriptorType::UniformBuffer, .Buffer = buffer},
        {.Binding = 1, .Type = DescriptorType::StorageBuffer, .Buffer = buffer},
        {.Binding = 4, .Type = DescriptorType::Sampler, .Sampler = sampler}};
    EXPECT_EQ(std::vector<DescriptorWrite>(writes.begin(), writes.end()), noTexture);
    EXPECT_EQ(std::vector<uint32_t>(missing.begin(), missing.end()), (std::vector<uint32_t>{2, 3, 5, 6}));
}

// An unwired sampled image gets the black image of the view dimension its layout declares: a view of another
// dimension is an invalid bind group on WebGPU and an undefined read on Vulkan. A 3D or cube array has none.
TEST(Set0DefaultFill, EachSampledImageGetsTheBlackImageOfItsViewDimension)
{
    const Set0BlackImages black{.View2D = TextureHandle{31}, .View2DArray = TextureHandle{32},
                                .Cube = TextureHandle{33}, .View3D = TextureHandle{34}};
    const SamplerHandle sampler{13};
    const auto image = [](uint32_t binding, uint32_t imageDim, bool arrayed)
    {
        DescriptorBinding layoutBinding = ComputeBinding(binding, DescriptorType::CombinedImageSampler);
        layoutBinding.imageDim = imageDim;
        layoutBinding.imageArrayed = arrayed;
        return layoutBinding;
    };
    DescriptorSetLayoutDesc layout{};
    layout.bindings = {image(0, 2, false), image(1, 2, true), image(2, 4, false), image(3, 3, false),
                       image(4, 4, true)};

    GameEngine::InlineVector<DescriptorWrite, kSet0InlineBindings> writes;
    GameEngine::InlineVector<uint32_t, kSet0InlineBindings> missing;
    CollectSet0PlaceholderWrites(layout, Written({}), BufferHandle{11}, black, sampler, writes, missing);
    const std::vector<DescriptorWrite> byDimension = {
        {.Binding = 0, .Type = DescriptorType::CombinedImageSampler, .Texture = black.View2D, .Sampler = sampler},
        {.Binding = 1, .Type = DescriptorType::CombinedImageSampler, .Texture = black.View2DArray, .Sampler = sampler},
        {.Binding = 2, .Type = DescriptorType::CombinedImageSampler, .Texture = black.Cube, .Sampler = sampler},
        {.Binding = 3, .Type = DescriptorType::CombinedImageSampler, .Texture = black.View3D, .Sampler = sampler}};
    EXPECT_EQ(std::vector<DescriptorWrite>(writes.begin(), writes.end()), byDimension);
    EXPECT_EQ(std::vector<uint32_t>(missing.begin(), missing.end()), (std::vector<uint32_t>{4}));
}

// The clouds' composite reads the sky light from a cube (uSkyIrradiance). A graph that does not wire it gets the
// black cube, from the shader's own reflection; its 2D scene color keeps the black 2D image.
TEST(Set0DefaultFill, TheCloudsCompositeSkyLightLeftOutGetsTheBlackCube)
{
    ShaderPackage package{};
    std::string error;
    ASSERT_TRUE(LoadShaderPkg("Shaders/volumetric_clouds_composite.shaderpkg", ShaderSourceKind::SpirV, package, &error))
        << error;
    const DescriptorSetMeta* set0 = nullptr;
    for (const DescriptorSetMeta& set : package.meta.Sets)
    {
        if (set.Set == 0)
            set0 = &set;
    }
    ASSERT_NE(set0, nullptr);
    DescriptorSetLayoutDesc layout{};
    MaterialBuilder::FillSetLayout(*set0, layout);

    const auto bindingOf = [&](std::string_view name)
    {
        for (const DescriptorBindingMeta& binding : set0->Bindings)
        {
            if (binding.Name == name)
                return binding.Binding;
        }
        ADD_FAILURE() << name << " is not in set 0 of the composite";
        return ~0u;
    };
    const uint32_t skyIrradiance = bindingOf("uSkyIrradiance");
    const uint32_t sceneColor = bindingOf("uSceneColor");

    const Set0BlackImages black{.View2D = TextureHandle{31}, .View2DArray = TextureHandle{32},
                                .Cube = TextureHandle{33}, .View3D = TextureHandle{34}};
    GameEngine::InlineVector<DescriptorWrite, kSet0InlineBindings> writes;
    GameEngine::InlineVector<uint32_t, kSet0InlineBindings> missing;
    CollectSet0PlaceholderWrites(layout, Written({}), BufferHandle{11}, black, SamplerHandle{13}, writes, missing);
    const auto boundTexture = [&](uint32_t binding)
    {
        for (const DescriptorWrite& write : writes)
        {
            if (write.Binding == binding)
                return write.Texture;
        }
        return TextureHandle{};
    };
    EXPECT_EQ(boundTexture(skyIrradiance).id, black.Cube.id) << "a samplerCube slot takes the black cube";
    EXPECT_EQ(boundTexture(sceneColor).id, black.View2D.id) << "a sampler2D slot keeps the black 2D image";
}

namespace
{
constexpr int kWarmupFills = 1;
constexpr int kMeasuredFills = 16;

// Completes a pass that wrote nothing with every placeholder kind and writes the set, after one completion that logs.
// Counts this thread's heap allocations.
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

    bool reported = false;
    measuredAllocations = 0;
    for (int fill = 0; fill < kWarmupFills + kMeasuredFills; ++fill)
    {
        uint64_t allocations = 0;
        {
            GameEngine::Memory::AllocationCountScope count(GameEngine::Memory::CountWindow::ThisThread);
            Set0Writes writes;
            CompleteSet0Writes(layout, meta, writes, placeholder, Set0BlackImages{.View2D = texture}, sampler, "Set0DefaultFill",
                               reported);
            EXPECT_FALSE(writes.Empty());
            device.WriteDescriptorSet(set, writes);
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

// A pass completes its writes on every frame, and writes a set that binds the upload ring on every frame. On the
// descriptor-buffer path, a steady fill of every placeholder kind takes nothing from the heap.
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
