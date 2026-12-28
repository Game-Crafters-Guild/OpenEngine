#include <gtest/gtest.h>
#include "Rendering/Core/Device.h"
#include "Rendering/Core/DescriptorWriter.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Memory/AllocationCountScope.h"
#include "Source/Vulkan/VulkanDevice/VulkanDevice.h"
#include "ScopedEnvVar.h"

#include <cstdint>
#include <string>

using namespace GameEngine::Rendering;
using GameEngine::Rendering::Tests::ScopedEnvVar;

TEST(DescriptorWriter, BatchUpdatesSmoke) {
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan;
    auto dev = DeviceFactory::CreateDevice(dd);
    ASSERT_TRUE(dev && dev->Initialize(dd));

    // Layout: binding 0 = UBO, binding 1 = CombinedImageSampler
    DescriptorSetLayoutDesc layout{};
    DescriptorBinding b0{}; b0.binding = 0; b0.type = DescriptorType::UniformBuffer; b0.count = 1; b0.shaderStages = 0x20; // compute
    DescriptorBinding b1{}; b1.binding = 1; b1.type = DescriptorType::CombinedImageSampler; b1.count = 1; b1.shaderStages = 0x10; // fragment
    layout.bindings.push_back(b0);
    layout.bindings.push_back(b1);

    DescriptorSetDesc ds{}; ds.layout = layout; ds.transient = true; ds.debugName = "DW_Set";
    DescriptorSetHandle h = dev->CreateDescriptorSet(ds);
    ASSERT_TRUE(h.IsValid());

    // Resources
    BufferHandle ubo = dev->CreateUploadBuffer(256, "DW_UBO");
    ASSERT_TRUE(ubo.IsValid());
    SamplerDesc sd{}; sd.debugName = "DW_Sampler";
    SamplerHandle samp = dev->CreateSampler(sd);
    ASSERT_TRUE(samp.IsValid());
    TextureDesc td{}; td.width = 1; td.height = 1; td.format = (uint32_t)TextureFormat::RGBA8_UNORM; td.usage = (uint32_t)TextureUsage::ShaderResource;
    TextureHandle tex = dev->CreateTexture(td);
    ASSERT_TRUE(tex.IsValid());

    // Writer: stage both bindings then flush
    DescriptorWriter writer(dev.get(), h);
    writer.AddUniformBuffer(0, ubo, 0, 256)
          .AddCombinedImageSampler(1, tex, samp)
          .Flush();

    // Cleanup
    dev->DestroyDescriptorSet(h);
    dev->DestroyTexture(tex);
    dev->DestroySampler(samp);
    dev->DestroyBuffer(ubo);

    SUCCEED();
}

// After one write on this thread, the binding helpers and both writers request no more memory
// than the backend's own UpdateDescriptorSet with the same lists, built before the count.
TEST(DescriptorWriter, WritesRequestNoMemoryBeyondTheBackendsOwn) {
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan;
    auto dev = DeviceFactory::CreateDevice(dd);
    ASSERT_TRUE(dev && dev->Initialize(dd));

    DescriptorSetLayoutDesc layout{};
    DescriptorBinding b0{}; b0.binding = 0; b0.type = DescriptorType::UniformBuffer; b0.count = 1; b0.shaderStages = kShaderStageCompute;
    DescriptorBinding b1{}; b1.binding = 1; b1.type = DescriptorType::CombinedImageSampler; b1.count = 1; b1.shaderStages = kShaderStageCompute;
    layout.bindings.push_back(b0);
    layout.bindings.push_back(b1);
    DescriptorSetDesc ds{}; ds.layout = layout; ds.debugName = "DW_CountSet";
    const DescriptorSetHandle set = dev->CreateDescriptorSet(ds);
    ASSERT_TRUE(set.IsValid());
    const BufferHandle ubo = dev->CreateUploadBuffer(256, "DW_CountUBO");
    SamplerDesc sd{}; sd.debugName = "DW_CountSampler";
    const SamplerHandle samp = dev->CreateSampler(sd);
    TextureDesc td{}; td.width = 1; td.height = 1; td.format = (uint32_t)TextureFormat::RGBA8_UNORM; td.usage = (uint32_t)TextureUsage::ShaderResource;
    const TextureHandle tex = dev->CreateTexture(td);
    ASSERT_TRUE(ubo.IsValid() && samp.IsValid() && tex.IsValid());

    ShaderMeta meta{};
    DescriptorSetMeta set0{}; set0.Set = 0;
    DescriptorBindingMeta uboMeta{}; uboMeta.Binding = 0; uboMeta.Name = "Globals"; uboMeta.Type = (uint32_t)DescriptorType::UniformBuffer; uboMeta.Count = 1; uboMeta.StagesMask = ShaderMetaStage::kCompute;
    DescriptorBindingMeta cisMeta{}; cisMeta.Binding = 1; cisMeta.Name = "Albedo"; cisMeta.Type = (uint32_t)DescriptorType::CombinedImageSampler; cisMeta.Count = 1; cisMeta.StagesMask = ShaderMetaStage::kCompute;
    set0.Bindings.push_back(uboMeta);
    set0.Bindings.push_back(cisMeta);
    meta.Sets.push_back(set0);

    DescriptorSetUpdate uboUpdate{}; uboUpdate.binding = 0; uboUpdate.type = DescriptorType::UniformBuffer;
    uboUpdate.buffers = {ubo}; uboUpdate.bufferOffsets = {0}; uboUpdate.bufferRanges = {256};
    DescriptorSetUpdate cisUpdate{}; cisUpdate.binding = 1; cisUpdate.type = DescriptorType::CombinedImageSampler;
    cisUpdate.textures = {tex}; cisUpdate.samplers = {samp};

    const auto backend = [&] { dev->UpdateDescriptorSet(set, uboUpdate); dev->UpdateDescriptorSet(set, cisUpdate); };
    const auto helpers = [&] { dev->UpdateBufferBinding(set, 0, ubo, 0, 256); dev->UpdateCombinedImageSamplerBinding(set, 1, tex, samp); };
    const auto writer = [&] { DescriptorWriter w(dev.get(), set); w.AddUniformBuffer(0, ubo, 0, 256).AddCombinedImageSampler(1, tex, samp).Flush(); };
    const auto named = [&] { NamedDescriptorWriter w(dev.get(), set, meta, 0); w.AddUniformBuffer("Globals", ubo, 0, 256).AddCombinedImageSampler("Albedo", tex, samp).Flush(); };
    const auto requests = [](const auto& write) {
        write();
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        for (int i = 0; i < 8; ++i)
            write();
        return scope.Count();
    };
    const uint64_t floor = requests(backend);
    const uint64_t viaHelpers = requests(helpers);
    const uint64_t viaWriter = requests(writer);
    const uint64_t viaNamed = requests(named);
    RecordProperty("backend", std::to_string(floor));
    RecordProperty("helpers", std::to_string(viaHelpers));
    RecordProperty("writer", std::to_string(viaWriter));
    RecordProperty("named", std::to_string(viaNamed));
    EXPECT_EQ(viaHelpers, floor);
    EXPECT_EQ(viaWriter, floor);
    EXPECT_EQ(viaNamed, floor);

    // A storage write of size 0 sends its range of 0 through the thread's update, with no request beyond the backend's.
    DescriptorSetLayoutDesc storageLayout{};
    DescriptorBinding sb{}; sb.binding = 0; sb.type = DescriptorType::StorageBuffer; sb.count = 1; sb.shaderStages = kShaderStageCompute;
    storageLayout.bindings.push_back(sb);
    DescriptorSetDesc sds{}; sds.layout = storageLayout; sds.debugName = "DW_CountStorageSet";
    const DescriptorSetHandle storageSet = dev->CreateDescriptorSet(sds);
    ASSERT_TRUE(storageSet.IsValid());
    DescriptorSetUpdate ssboUpdate{}; ssboUpdate.binding = 0; ssboUpdate.type = DescriptorType::StorageBuffer;
    ssboUpdate.buffers = {ubo}; ssboUpdate.bufferOffsets = {0}; ssboUpdate.bufferRanges = {0};
    const uint64_t storageFloor = requests([&] { dev->UpdateDescriptorSet(storageSet, ssboUpdate); });
    const uint64_t viaStorageWriter = requests([&] { DescriptorWriter w(dev.get(), storageSet); w.AddStorageBuffer(0, ubo, 0, 0).Flush(); });
    RecordProperty("storageBackend", std::to_string(storageFloor));
    RecordProperty("storageWriter", std::to_string(viaStorageWriter));
    EXPECT_EQ(viaStorageWriter, storageFloor);

    // A set of 24 bindings, the size of the largest pass set (23 writes), with storage-image views: a named writer
    // keeps every write inline and requests no memory beyond the binding helpers.
    constexpr uint32_t kBindingsOfEachKind = 8;
    TextureDesc sid{}; sid.width = 4; sid.height = 4; sid.format = (uint32_t)TextureFormat::RGBA8_UNORM;
    sid.usage = (uint32_t)(TextureUsage::ShaderResource | TextureUsage::UnorderedAccess); sid.debugName = "DW_CountStorageImage";
    const TextureHandle storageImage = dev->CreateTexture(sid);
    ASSERT_TRUE(storageImage.IsValid());
    TextureViewDesc vd{}; vd.viewType = TextureViewType::View2D; vd.levelCount = 1; vd.layerCount = 1;
    const TextureViewHandle storageView = dev->CreateTextureView(storageImage, vd);
    ASSERT_TRUE(storageView.IsValid());
    DescriptorSetLayoutDesc largeLayout{};
    ShaderMeta largeMeta{};
    DescriptorSetMeta largeSet0{}; largeSet0.Set = 0;
    for (uint32_t i = 0; i < 3 * kBindingsOfEachKind; ++i)
    {
        const uint32_t kind = i / kBindingsOfEachKind;
        DescriptorBinding b{}; b.binding = i; b.count = 1; b.shaderStages = kShaderStageCompute;
        b.type = kind == 0 ? DescriptorType::UniformBuffer : kind == 1 ? DescriptorType::CombinedImageSampler : DescriptorType::StorageImage;
        largeLayout.bindings.push_back(b);
        DescriptorBindingMeta m{}; m.Binding = i; m.Name = "b" + std::to_string(i); m.Count = 1; m.StagesMask = ShaderMetaStage::kCompute;
        largeSet0.Bindings.push_back(m);
    }
    largeMeta.Sets.push_back(largeSet0);
    DescriptorSetDesc lds{}; lds.layout = largeLayout; lds.debugName = "DW_CountLargeSet";
    const DescriptorSetHandle largeSet = dev->CreateDescriptorSet(lds);
    ASSERT_TRUE(largeSet.IsValid());
    const auto largeHelpers = [&] {
        for (uint32_t i = 0; i < kBindingsOfEachKind; ++i)
        {
            dev->UpdateBufferBinding(largeSet, i, ubo, 0, 256);
            dev->UpdateCombinedImageSamplerBinding(largeSet, kBindingsOfEachKind + i, tex, samp);
            dev->UpdateStorageImageBinding(largeSet, 2 * kBindingsOfEachKind + i, storageView);
        }
    };
    const auto largeNamed = [&] {
        NamedDescriptorWriter w(dev.get(), largeSet, largeMeta, 0);
        for (uint32_t i = 0; i < kBindingsOfEachKind; ++i)
        {
            w.AddUniformBuffer(largeMeta.Sets[0].Bindings[i].Name, ubo, 0, 256);
            w.AddCombinedImageSampler(largeMeta.Sets[0].Bindings[kBindingsOfEachKind + i].Name, tex, samp);
            w.AddStorageImage(largeMeta.Sets[0].Bindings[2 * kBindingsOfEachKind + i].Name, storageView);
        }
        w.Flush();
    };
    const uint64_t largeFloor = requests(largeHelpers);
    const uint64_t viaLargeNamed = requests(largeNamed);
    RecordProperty("largeHelpers", std::to_string(largeFloor));
    RecordProperty("largeNamed", std::to_string(viaLargeNamed));
    EXPECT_EQ(viaLargeNamed, largeFloor) << "a writer of a pass-sized set requests memory beyond the binding helpers";

    dev->DestroyDescriptorSet(largeSet);
    dev->DestroyTextureView(storageView);
    dev->DestroyTexture(storageImage);
    dev->DestroyDescriptorSet(storageSet);
    dev->DestroyDescriptorSet(set);
    dev->DestroyTexture(tex);
    dev->DestroySampler(samp);
    dev->DestroyBuffer(ubo);
}

// The Vulkan device writes a set's updates, one at a time or as a batch, with no memory request once the thread has written.
// The device uses the descriptor-pool path: a descriptor-buffer device returns before the pool writes.
TEST(DescriptorWriter, VulkanUpdatesRequestNoMemoryOnceTheThreadHasWritten) {
    const ScopedEnvVar poolPath("GE_VK_USE_DESCRIPTOR_BUFFER", "0");
    DeviceDesc dd{}; dd.preferredAPI = GraphicsAPI::Vulkan;
    auto dev = DeviceFactory::CreateDevice(dd);
    ASSERT_TRUE(dev && dev->Initialize(dd));
    if (dev->IsDescriptorBufferEnabled())
        GTEST_SKIP() << "GE_VK_USE_DESCRIPTOR_BUFFER=0 did not move this device to the descriptor-pool path";

    DescriptorSetLayoutDesc layout{};
    DescriptorBinding b0{}; b0.binding = 0; b0.type = DescriptorType::UniformBuffer; b0.count = 1; b0.shaderStages = kShaderStageCompute;
    DescriptorBinding b1{}; b1.binding = 1; b1.type = DescriptorType::CombinedImageSampler; b1.count = 1; b1.shaderStages = kShaderStageCompute;
    DescriptorBinding b2{}; b2.binding = 2; b2.type = DescriptorType::StorageBuffer; b2.count = 1; b2.shaderStages = kShaderStageCompute;
    layout.bindings = {b0, b1, b2};
    DescriptorSetDesc ds{}; ds.layout = layout; ds.debugName = "DW_VulkanUpdateSet";
    const DescriptorSetHandle set = dev->CreateDescriptorSet(ds);
    ASSERT_TRUE(set.IsValid());
    const BufferHandle ubo = dev->CreateUploadBuffer(256, "DW_VulkanUpdateUBO");
    SamplerDesc sd{}; sd.debugName = "DW_VulkanUpdateSampler";
    const SamplerHandle samp = dev->CreateSampler(sd);
    TextureDesc td{}; td.width = 1; td.height = 1; td.format = (uint32_t)TextureFormat::RGBA8_UNORM; td.usage = (uint32_t)TextureUsage::ShaderResource;
    const TextureHandle tex = dev->CreateTexture(td);
    ASSERT_TRUE(ubo.IsValid() && samp.IsValid() && tex.IsValid());

    DescriptorSetUpdate updates[3]{};
    updates[0].binding = 0; updates[0].type = DescriptorType::UniformBuffer;
    updates[0].buffers = {ubo}; updates[0].bufferOffsets = {0}; updates[0].bufferRanges = {256};
    updates[1].binding = 1; updates[1].type = DescriptorType::CombinedImageSampler;
    updates[1].textures = {tex}; updates[1].samplers = {samp};
    updates[2].binding = 2; updates[2].type = DescriptorType::StorageBuffer;
    updates[2].buffers = {ubo}; updates[2].bufferOffsets = {0}; updates[2].bufferRanges = {256};

    const auto requests = [](const auto& write) {
        write();
        GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
        // 72 rounds: the batch closes 72 scopes and the single updates 216, so each window holds the scope's check at every 64th close.
        for (int i = 0; i < 72; ++i)
            write();
        return scope.Count();
    };
    const uint64_t single = requests([&] { for (const DescriptorSetUpdate& u : updates) dev->UpdateDescriptorSet(set, u); });
    const uint64_t batch = requests([&] { dev->UpdateDescriptorSetBatch(set, updates); });
    RecordProperty("descriptorBuffer", dev->IsDescriptorBufferEnabled() ? "on" : "off");
    RecordProperty("single", std::to_string(single));
    RecordProperty("batch", std::to_string(batch));
    EXPECT_EQ(single, 0u);
    EXPECT_EQ(batch, 0u);

    dev->DestroyDescriptorSet(set);
    dev->DestroyTexture(tex);
    dev->DestroySampler(samp);
    dev->DestroyBuffer(ubo);
}

// Keeps each update that reaches the backend, with no GPU device behind it.
class RecordingDevice final : public VulkanDevice
{
  public:
    std::vector<DescriptorSetUpdate> Sent;
    void UpdateDescriptorSet(DescriptorSetHandle, const DescriptorSetUpdate& update) override { Sent.push_back(update); }
};

// The writers send one update for each Add, in Add order, at the binding that the name has.
// A storage buffer's range goes as given, also 0; the backend binds a range of 0 as the whole buffer.
TEST(DescriptorWriter, SendsEachAddInOrderAtItsBinding) {
    RecordingDevice dev;
    const DescriptorSetHandle set(1, 1);
    DescriptorWriter(&dev, set).AddUniformBuffer(0, BufferHandle(1, 1), 0, 16).AddTextures(1, {TextureHandle(2, 1)})
        .AddAccelerationStructure(2, TlasSlotHandle(3, 1)).AddStorageBuffer(3, BufferHandle(4, 1), 32, 0).Flush();
    ASSERT_EQ(dev.Sent.size(), 4u);
    EXPECT_EQ(dev.Sent[3].binding, 3u);
    EXPECT_EQ(dev.Sent[3].type, DescriptorType::StorageBuffer);
    EXPECT_EQ(dev.Sent[3].bufferOffsets, std::vector<size_t>{32});
    EXPECT_EQ(dev.Sent[3].bufferRanges, std::vector<size_t>{0});
    EXPECT_EQ(dev.Sent[0].binding, 0u);
    EXPECT_EQ(dev.Sent[0].buffers.size(), 1u);
    EXPECT_EQ(dev.Sent[1].binding, 1u);
    EXPECT_EQ(dev.Sent[1].textures.size(), 1u);
    EXPECT_EQ(dev.Sent[2].binding, 2u);
    EXPECT_EQ(dev.Sent[2].type, DescriptorType::AccelerationStructure);
    EXPECT_EQ(dev.Sent[2].accelerationStructures.size(), 1u);
    EXPECT_TRUE(dev.Sent[2].buffers.empty());

    ShaderMeta meta{};
    DescriptorSetMeta set0{}; set0.Set = 0;
    DescriptorBindingMeta ubo{}; ubo.Binding = 4; ubo.Name = "Params";
    DescriptorBindingMeta image{}; image.Binding = 7; image.Name = "uOut";
    set0.Bindings = {ubo, image};
    meta.Sets.push_back(set0);
    NamedDescriptorWriter(&dev, set, meta, 0)
        .AddUniformBuffer("Params", BufferHandle(1, 1), 0, 16)
        .AddStorageImage("uOut", TextureViewHandle(5, 1))
        .Flush();
    ASSERT_EQ(dev.Sent.size(), 6u);
    EXPECT_EQ(dev.Sent[4].binding, 4u);
    EXPECT_EQ(dev.Sent[5].binding, 7u);
    EXPECT_EQ(dev.Sent[5].type, DescriptorType::StorageImage);
    ASSERT_EQ(dev.Sent[5].textureViews.size(), 1u);
    EXPECT_TRUE(dev.Sent[5].textures.empty());
}
