// An object that the Metal device makes outside a frame is freed when nothing uses it. No autorelease pool drains
// on the test thread, as in a game's update between two frames.

#include <gtest/gtest.h>

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Utils/TextureUploadHelpers.h"

#include "../Source/Metal/MetalCommandList.h"
#include "../Source/Metal/MetalDevice.h"
#include "MetalTestDevice.h"

#include <objc/runtime.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{

using Tests::CreateHeadlessMetalDevice;

constexpr std::chrono::seconds kReleaseTimeout{2};
constexpr uint64_t kGpuWaitNs = 5'000'000'000ull;
constexpr uint32_t kTextureDim = 4;
constexpr uint32_t kTexelBytes = 4;
constexpr size_t kFillBytes = 256;
// The bytes of this word differ, so FillBuffer writes it with a compute encoder.
constexpr uint32_t kFillWord = 0x01020304u;
// Every label that a test gives starts with this prefix. The labels are longer than a string in a tagged pointer.
constexpr std::string_view kLabelPrefix = "MetalObjectLifetime.";

// Keeps a weak reference to each object that it is given. The runtime sets a weak reference to null when its
// object is freed.
class WeakReferences
{
  public:
    WeakReferences() = default;
    WeakReferences(const WeakReferences&) = delete;
    WeakReferences& operator=(const WeakReferences&) = delete;

    ~WeakReferences()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        for (size_t slot = 0; slot < m_Count; ++slot)
        {
            objc_storeWeak(&m_Objects[slot], nullptr);
        }
    }

    // Keeps no object that it is given later.
    void Stop()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Recording = false;
    }

    size_t RecordedCount()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        return m_Count;
    }

    // Waits until each kept object is freed, at most for the timeout. Returns how many are alive.
    size_t LiveCountAfter(std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        size_t live = LiveCount();
        while (live != 0 && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            live = LiveCount();
        }
        return live;
    }

  protected:
    void Keep(id object)
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_Recording && object != nullptr && m_Count < kCapacity)
        {
            objc_storeWeak(&m_Objects[m_Count++], object);
        }
    }

  private:
    static constexpr size_t kCapacity = 64;

    size_t LiveCount()
    {
        // objc_loadWeak returns an autoreleased reference. This pool releases it.
        const NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
        std::lock_guard<std::mutex> lock(m_Mutex);
        size_t live = 0;
        for (size_t slot = 0; slot < m_Count; ++slot)
        {
            if (objc_loadWeak(&m_Objects[slot]) != nullptr)
            {
                ++live;
            }
        }
        return live;
    }

    std::mutex m_Mutex;
    std::array<id, kCapacity> m_Objects{};
    size_t m_Count = 0;
    bool m_Recording = true;
};

// Replaces one instance method of a class while it lives, and keeps a weak reference to each object that the method
// returns. Each Slot has its own original method, so recorders of different methods can live at the same time.
template <int Slot, typename... Arguments>
class ResultRecorder : public WeakReferences
{
  public:
    ResultRecorder(Class owner, const char* selectorName)
    {
        m_Method = class_getInstanceMethod(owner, sel_registerName(selectorName));
        if (m_Method != nullptr)
        {
            s_Original = method_getImplementation(m_Method);
            s_Active.store(this);
            method_setImplementation(m_Method, reinterpret_cast<IMP>(&Record));
        }
    }

    ~ResultRecorder()
    {
        if (m_Method != nullptr)
        {
            method_setImplementation(m_Method, s_Original);
            s_Active.store(nullptr);
        }
    }

    bool IsInstalled() const { return m_Method != nullptr; }

  private:
    static id Record(id self, SEL selector, Arguments... arguments)
    {
        const id result = reinterpret_cast<id (*)(id, SEL, Arguments...)>(s_Original)(self, selector, arguments...);
        if (ResultRecorder* recorder = s_Active.load())
        {
            recorder->Keep(result);
        }
        return result;
    }

    static inline IMP s_Original = nullptr;
    static inline std::atomic<ResultRecorder*> s_Active{nullptr};

    Method m_Method = nullptr;
};

// Records each command buffer that a queue of the queue's class returns.
class CommandBufferRecorder : public ResultRecorder<0>
{
  public:
    explicit CommandBufferRecorder(MTL::CommandQueue* queue)
        : ResultRecorder(object_getClass(reinterpret_cast<id>(queue)), "commandBuffer")
    {
    }
};

// Each records the encoders of one kind that a command buffer of the given class makes.
using BlitEncoderRecorder = ResultRecorder<1>;
using ComputeEncoderRecorder = ResultRecorder<2>;
using RenderEncoderRecorder = ResultRecorder<3, id>;
using AccelerationStructureEncoderRecorder = ResultRecorder<4>;

// The class of the command buffers that the queue makes.
Class CommandBufferClass(MTL::CommandQueue* queue)
{
    // The probe command buffer is autoreleased. This pool releases it.
    const NS::SharedPtr<NS::AutoreleasePool> pool = NS::TransferPtr(NS::AutoreleasePool::alloc()->init());
    return object_getClass(reinterpret_cast<id>(queue->commandBuffer()));
}

// Replaces +[NSString stringWithCString:encoding:], the call of NS::String::string, while it lives, and keeps a weak
// reference to each string whose text starts with kLabelPrefix.
class LabelRecorder : public WeakReferences
{
  public:
    LabelRecorder()
    {
        m_Method = class_getClassMethod(objc_getClass("NSString"), sel_registerName("stringWithCString:encoding:"));
        if (m_Method != nullptr)
        {
            s_Original = method_getImplementation(m_Method);
            s_Active.store(this);
            method_setImplementation(m_Method, reinterpret_cast<IMP>(&Record));
        }
    }

    ~LabelRecorder()
    {
        if (m_Method != nullptr)
        {
            method_setImplementation(m_Method, s_Original);
            s_Active.store(nullptr);
        }
    }

    bool IsInstalled() const { return m_Method != nullptr; }

  private:
    static id Record(id self, SEL selector, const char* text, NS::UInteger encoding)
    {
        const id string =
            reinterpret_cast<id (*)(id, SEL, const char*, NS::UInteger)>(s_Original)(self, selector, text, encoding);
        LabelRecorder* recorder = s_Active.load();
        if (recorder != nullptr && text != nullptr && std::string_view(text).starts_with(kLabelPrefix))
        {
            recorder->Keep(string);
        }
        return string;
    }

    static inline IMP s_Original = nullptr;
    static inline std::atomic<LabelRecorder*> s_Active{nullptr};

    Method m_Method = nullptr;
};

TextureHandle CreateUploadTarget(IDevice& device)
{
    TextureDesc desc{};
    desc.width = kTextureDim;
    desc.height = kTextureDim;
    desc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    return device.CreateTexture(desc);
}

TextureHandle CreateRenderTarget(IDevice& device, uint32_t width, uint32_t mipLevels)
{
    TextureDesc desc{};
    desc.width = width;
    desc.height = width;
    desc.mipLevels = mipLevels;
    desc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    desc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget | TextureUsage::ShaderResource);
    return device.CreateTexture(desc);
}

// The path of a CPU texture in a game's update: each upload records and submits one command list.
TEST(MetalCommandBufferLifetime, UploadsOutsideAFrameFreeTheirCommandBuffers)
{
    auto device = CreateHeadlessMetalDevice();
    if (!device)
    {
        GTEST_SKIP() << "Metal backend unavailable";
    }
    auto& metal = static_cast<MetalDevice&>(*device);
    const TextureHandle texture = CreateUploadTarget(*device);
    ASSERT_TRUE(texture.IsValid());
    const std::vector<uint8_t> pixels(kTextureDim * kTextureDim * kTexelBytes, 0x7F);

    constexpr size_t kUploads = 8;
    CommandBufferRecorder recorder(metal.GetQueue(IDevice::QueueType::Graphics));
    ASSERT_TRUE(recorder.IsInstalled());
    for (size_t uploadIndex = 0; uploadIndex < kUploads; ++uploadIndex)
    {
        const TextureUploadEntry upload{texture, pixels.data(), kTextureDim, kTextureDim, 1,
                                        kTextureDim * kTexelBytes, 0,
                                        uploadIndex == 0 ? ResourceState::Undefined : ResourceState::ShaderResource};
        ASSERT_TRUE(UploadTexturesBatched(device.get(), &upload, 1, "CommandBufferLifetime"));
    }
    recorder.Stop();
    device->WaitForIdle();

    EXPECT_EQ(recorder.RecordedCount(), kUploads);
    EXPECT_EQ(recorder.LiveCountAfter(kReleaseTimeout), 0u) << "completed upload command buffers are still alive";
    device->DestroyTexture(texture);
    device->Shutdown();
}

// One list opens each kind of encoder: a compute fill, a render pass in a debug group with a marker, a render-pass
// clear, a scaled mip blit and a blit fill.
TEST(MetalCommandBufferLifetime, AListWithEachEncoderKindOutsideAFrameFreesItsBufferEncodersAndLabels)
{
    auto device = CreateHeadlessMetalDevice();
    if (!device)
    {
        GTEST_SKIP() << "Metal backend unavailable";
    }
    auto& metal = static_cast<MetalDevice&>(*device);
    BufferDesc bufferDesc{};
    bufferDesc.size = kFillBytes;
    bufferDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst);
    const BufferHandle buffer = device->CreateBuffer(bufferDesc);
    const TextureHandle target = CreateRenderTarget(*device, kTextureDim, 1);
    const TextureHandle mipChain = CreateRenderTarget(*device, kTextureDim * 2, 2);
    ASSERT_TRUE(buffer.IsValid() && target.IsValid() && mipChain.IsValid());
    RenderPassDesc pass{};
    pass.colorTargets[0] = target;
    pass.colorTargetCount = 1;

    MTL::CommandQueue* queue = metal.GetQueue(IDevice::QueueType::Graphics);
    const Class commandBufferClass = CommandBufferClass(queue);
    CommandBufferRecorder buffers(queue);
    BlitEncoderRecorder blitEncoders(commandBufferClass, "blitCommandEncoder");
    ComputeEncoderRecorder computeEncoders(commandBufferClass, "computeCommandEncoder");
    RenderEncoderRecorder renderEncoders(commandBufferClass, "renderCommandEncoderWithDescriptor:");
    LabelRecorder labels;
    ASSERT_TRUE(buffers.IsInstalled());
    ASSERT_TRUE(blitEncoders.IsInstalled());
    ASSERT_TRUE(computeEncoders.IsInstalled());
    ASSERT_TRUE(renderEncoders.IsInstalled());
    ASSERT_TRUE(labels.IsInstalled());
    const std::unique_ptr<CommandList> list = device->CreateCommandList(IDevice::QueueType::Graphics);
    list->Begin();
    list->BeginEvent("MetalObjectLifetime.Fill");
    list->FillBuffer(buffer, 0, kFillBytes, kFillWord);
    list->EndEvent();
    list->BeginEvent("MetalObjectLifetime.Pass");
    list->BeginRenderPass(pass);
    list->SetMarker("MetalObjectLifetime.Marker");
    list->EndRenderPass();
    list->EndEvent();
    list->ClearColorImageSubresource(target, 0, 0, GameEngine::ColorLinear(1.0f, 0.0f, 0.0f, 1.0f));
    list->BlitImageMip(mipChain, 0, 1);
    list->FillBuffer(buffer, 0, kFillBytes, 0u);
    list->End();
    device->ExecuteCommandLists({list.get()});
    buffers.Stop();
    blitEncoders.Stop();
    computeEncoders.Stop();
    renderEncoders.Stop();
    labels.Stop();
    device->WaitForIdle();

    EXPECT_EQ(buffers.RecordedCount(), 1u);
    EXPECT_EQ(blitEncoders.RecordedCount(), 1u);
    // The word fill, and the indirect-count translation that a render pass encodes ahead of its draws.
    EXPECT_GE(computeEncoders.RecordedCount(), 1u);
    // The render pass, the clear and the mip blit.
    EXPECT_EQ(renderEncoders.RecordedCount(), 3u);
    // The two event names and the marker, and the label of each encoder that an event names.
    EXPECT_GE(labels.RecordedCount(), 3u);
    EXPECT_EQ(buffers.LiveCountAfter(kReleaseTimeout), 0u) << "the completed command buffer is still alive";
    EXPECT_EQ(blitEncoders.LiveCountAfter(kReleaseTimeout), 0u) << "blit encoders are still alive";
    EXPECT_EQ(computeEncoders.LiveCountAfter(kReleaseTimeout), 0u) << "compute encoders are still alive";
    EXPECT_EQ(renderEncoders.LiveCountAfter(kReleaseTimeout), 0u) << "render encoders are still alive";
    EXPECT_EQ(labels.LiveCountAfter(kReleaseTimeout), 0u) << "labels of the completed command buffer are still alive";
    device->DestroyBuffer(buffer);
    device->DestroyTexture(target);
    device->DestroyTexture(mipChain);
    device->Shutdown();
}

// A BLAS or TLAS build opens this encoder (MetalAccelerationStructures records into the list).
TEST(MetalCommandBufferLifetime, AnAccelerationStructureEncoderOpenedOutsideAFrameIsFreed)
{
    auto device = CreateHeadlessMetalDevice();
    if (!device)
    {
        GTEST_SKIP() << "Metal backend unavailable";
    }
    if (device->GetAccelerationStructureBackend() == nullptr)
    {
        GTEST_SKIP() << "the device has no ray query support";
    }
    auto& metal = static_cast<MetalDevice&>(*device);
    AccelerationStructureEncoderRecorder encoders(CommandBufferClass(metal.GetQueue(IDevice::QueueType::Graphics)),
                                                  "accelerationStructureCommandEncoder");
    ASSERT_TRUE(encoders.IsInstalled());
    const std::unique_ptr<CommandList> list = device->CreateCommandList(IDevice::QueueType::Graphics);
    list->Begin();
    EXPECT_NE(static_cast<MetalCommandList&>(*list).EnsureAccelerationStructureEncoder(), nullptr);
    list->End();
    device->ExecuteCommandLists({list.get()});
    encoders.Stop();
    device->WaitForIdle();

    EXPECT_EQ(encoders.RecordedCount(), 1u);
    EXPECT_EQ(encoders.LiveCountAfter(kReleaseTimeout), 0u) << "the acceleration-structure encoder is still alive";
    device->Shutdown();
}

// An idle wait commits one marker command buffer to each queue.
TEST(MetalCommandBufferLifetime, AnIdleWaitOutsideAFrameFreesItsCommandBuffers)
{
    auto device = CreateHeadlessMetalDevice();
    if (!device)
    {
        GTEST_SKIP() << "Metal backend unavailable";
    }
    auto& metal = static_cast<MetalDevice&>(*device);

    CommandBufferRecorder recorder(metal.GetQueue(IDevice::QueueType::Graphics));
    ASSERT_TRUE(recorder.IsInstalled());
    device->WaitForIdle();
    recorder.Stop();

    EXPECT_GT(recorder.RecordedCount(), 0u);
    EXPECT_EQ(recorder.LiveCountAfter(kReleaseTimeout), 0u) << "completed idle-wait command buffers are still alive";
    device->Shutdown();
}

TEST(MetalCommandBufferLifetime, ATextureUploadSubmittedOutsideAFrameFreesItsCommandBuffer)
{
    auto device = CreateHeadlessMetalDevice();
    if (!device)
    {
        GTEST_SKIP() << "Metal backend unavailable";
    }
    auto& metal = static_cast<MetalDevice&>(*device);
    const TextureHandle texture = CreateUploadTarget(*device);
    ASSERT_TRUE(texture.IsValid());
    const std::vector<uint8_t> pixels(kTextureDim * kTextureDim * kTexelBytes, 0x7F);
    IDevice::TextureUploadRequest request{};
    request.Texture = texture;
    request.Pixels = pixels.data();
    request.Width = kTextureDim;
    request.Height = kTextureDim;
    request.RowPitchBytes = kTextureDim * kTexelBytes;

    CommandBufferRecorder recorder(metal.GetQueue(IDevice::QueueType::Graphics));
    ASSERT_TRUE(recorder.IsInstalled());
    const IDevice::GpuSyncToken token = device->SubmitTextureUploads(&request, 1);
    recorder.Stop();
    ASSERT_TRUE(token.IsValid());
    ASSERT_TRUE(device->WaitGpuSyncToken(token, kGpuWaitNs));

    EXPECT_EQ(recorder.RecordedCount(), 1u);
    EXPECT_EQ(recorder.LiveCountAfter(kReleaseTimeout), 0u) << "the completed upload command buffer is still alive";
    device->DestroyTexture(texture);
    device->Shutdown();
}

// A submit that signals a semaphore commits one command buffer for the signal. The first submit commits on the
// calling thread. The second waits for the first, so it commits in a notification block unless the GPU signaled first.
TEST(MetalCommandBufferLifetime, SubmitSignalsOutsideAFrameFreeTheirCommandBuffers)
{
    auto device = CreateHeadlessMetalDevice();
    if (!device)
    {
        GTEST_SKIP() << "Metal backend unavailable";
    }
    auto& metal = static_cast<MetalDevice&>(*device);
    const SemaphoreHandle first = device->CreateTimelineSemaphore(0);
    const SemaphoreHandle second = device->CreateTimelineSemaphore(0);
    ASSERT_TRUE(first.IsValid());
    ASSERT_TRUE(second.IsValid());

    CommandBufferRecorder recorder(metal.GetQueue(IDevice::QueueType::Graphics));
    ASSERT_TRUE(recorder.IsInstalled());
    ASSERT_TRUE(device->QueueSubmit(IDevice::QueueType::Graphics, {}, {}, {{first, 1}}));
    ASSERT_TRUE(device->QueueSubmit(IDevice::QueueType::Graphics, {}, {{first, 1}}, {{second, 1}}));
    ASSERT_TRUE(device->WaitTimelineSemaphoreValue(second, 1, kGpuWaitNs));
    recorder.Stop();

    EXPECT_EQ(recorder.RecordedCount(), 2u);
    EXPECT_EQ(recorder.LiveCountAfter(kReleaseTimeout), 0u) << "completed signal command buffers are still alive";
    device->DestroySemaphore(first);
    device->DestroySemaphore(second);
    device->Shutdown();
}

// The label of each resource kind that takes a debug name. The resources are freed when the device shuts down.
TEST(MetalLabelLifetime, ResourcesNamedOutsideAFrameFreeTheirLabels)
{
    auto device = CreateHeadlessMetalDevice();
    if (!device)
    {
        GTEST_SKIP() << "Metal backend unavailable";
    }
    LabelRecorder labels;
    ASSERT_TRUE(labels.IsInstalled());
    const BufferHandle buffer = device->CreateUploadBuffer(kFillBytes, "MetalObjectLifetime.Buffer");
    TextureDesc textureDesc{};
    textureDesc.width = kTextureDim;
    textureDesc.height = kTextureDim;
    textureDesc.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
    textureDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource);
    textureDesc.debugName = "MetalObjectLifetime.Texture";
    const TextureHandle texture = device->CreateTexture(textureDesc);
    TextureViewDesc viewDesc{};
    viewDesc.debugName = "MetalObjectLifetime.View";
    const TextureViewHandle view = device->CreateTextureView(texture, viewDesc);
    SamplerDesc samplerDesc{};
    samplerDesc.debugName = "MetalObjectLifetime.Sampler";
    const SamplerHandle sampler = device->CreateSampler(samplerDesc);
    DescriptorBinding binding{};
    binding.type = DescriptorType::UniformBuffer;
    binding.shaderStages = kShaderStageCompute;
    DescriptorSetDesc setDesc{};
    setDesc.layout.bindings.push_back(binding);
    setDesc.debugName = "MetalObjectLifetime.DescriptorSet";
    const DescriptorSetHandle set = device->CreateDescriptorSet(setDesc);
    labels.Stop();
    ASSERT_TRUE(buffer.IsValid() && texture.IsValid() && view.IsValid() && sampler.IsValid() && set.IsValid());

    device->DestroyDescriptorSet(set);
    device->DestroySampler(sampler);
    device->DestroyTextureView(view);
    device->DestroyTexture(texture);
    device->DestroyBuffer(buffer);
    device->Shutdown();

    EXPECT_EQ(labels.RecordedCount(), 5u);
    EXPECT_EQ(labels.LiveCountAfter(kReleaseTimeout), 0u) << "labels of freed resources are still alive";
}

} // namespace
