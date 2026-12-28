#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "ScopedEnvVar.h"
#include "TestUtils.h"
#include "Vulkan/VulkanCommandList.h"
#include "Vulkan/VulkanDevice/VulkanDevice.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine::Rendering;

namespace
{
constexpr uint32_t kWidth = 8;
constexpr uint32_t kMipCount = 2;
constexpr uint32_t kLayerCount = 2;
constexpr uint32_t kPixelCount = kLayerCount * (kWidth * kWidth + (kWidth / 2) * (kWidth / 2));
constexpr uint64_t kTimeoutNanoseconds = 5'000'000'000;
// Longer than a submit of these sizes runs, so work that is not done by then waits for something.
constexpr uint64_t kHeldNanoseconds = 200'000'000;

// `salt` makes the content of one upload differ from every other upload of the process: a new texture can get the
// memory of an old one, with the old texels in it.
uint32_t Pixel(uint32_t x, uint32_t y, uint32_t mip, uint32_t layer, uint32_t salt = 0)
{
    return (17u + x * 19u) | ((23u + y * 17u) << 8u) |
           ((31u + mip * 53u + layer * 71u) << 16u) | ((0xffu - salt) << 24u);
}

std::unique_ptr<CommandList> EmptyList(IDevice& device, IDevice::QueueType queue)
{
    auto list = device.CreateCommandList(queue);
    list->Begin();
    list->End();
    return list;
}

// Holds the graphics queue: a wait on a timeline value covers every later submit of its queue. The transfer queue
// gives the value, so it must be a queue of its own.
class HeldGraphicsQueue
{
  public:
    explicit HeldGraphicsQueue(IDevice& device)
        : m_Device(device), m_Gate(device.CreateTimelineSemaphore()),
          m_Blocked(EmptyList(device, IDevice::QueueType::Graphics))
    {
        EXPECT_TRUE(m_Device.QueueSubmit(IDevice::QueueType::Graphics, {m_Blocked.get()}, {{m_Gate, 1}}, {}));
    }
    HeldGraphicsQueue(const HeldGraphicsQueue&) = delete;
    HeldGraphicsQueue& operator=(const HeldGraphicsQueue&) = delete;
    ~HeldGraphicsQueue()
    {
        Release();
        m_Device.WaitForIdle();
        m_Device.DestroySemaphore(m_Gate);
    }

    void Release()
    {
        if (m_Signal)
            return;
        m_Signal = EmptyList(m_Device, IDevice::QueueType::Transfer);
        EXPECT_TRUE(m_Device.QueueSubmit(IDevice::QueueType::Transfer, {m_Signal.get()}, {}, {{m_Gate, 1}}));
    }

  private:
    IDevice& m_Device;
    SemaphoreHandle m_Gate{};
    std::unique_ptr<CommandList> m_Blocked;
    std::unique_ptr<CommandList> m_Signal;
};
} // namespace

// One texture with mips and layers, and a compute dispatch that writes each of its texels to a readback buffer.
class TextureUploadReadback : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        DeviceDesc description{};
        description.preferredAPI = GraphicsAPI::Vulkan;
        description.enableDebugLayer = true;
        description.enableSwapchain = false;
        m_Device = DeviceFactory::CreateDevice(description);
        if (!m_Device || !m_Device->Initialize(description))
        {
            m_Device.reset();
            GTEST_SKIP() << "Vulkan device is unavailable";
        }
        if (!m_Device->GetValidationStats().Enabled)
            GTEST_SKIP() << "VK_LAYER_KHRONOS_validation is unavailable";
        auto* vulkan = static_cast<VulkanDevice*>(m_Device.get());
        if (vulkan->GetTransferQueueFamilyIndex() == vulkan->GetGraphicsQueueFamilyIndex())
            GTEST_SKIP() << "A dedicated transfer queue family is required";
        RecordProperty("synchronization2", vulkan->SupportsSynchronization2() ? "true" : "false");
        m_Device->ResetValidationStats();
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        if (m_Descriptor.IsValid())
            m_Device->DestroyDescriptorSet(m_Descriptor);
        if (m_Pipeline.IsValid())
            m_Device->DestroyPipeline(m_Pipeline);
        if (m_Sampler.IsValid())
            m_Device->DestroySampler(m_Sampler);
        if (m_Readback.IsValid())
            m_Device->DestroyBuffer(m_Readback);
        if (m_Output.IsValid())
            m_Device->DestroyBuffer(m_Output);
        if (m_Texture.IsValid())
            m_Device->DestroyTexture(m_Texture);
        if (m_Completion.IsValid())
            m_Device->DestroySemaphore(m_Completion);
        const ValidationStats validation = m_Device->GetValidationStats();
        EXPECT_EQ(validation.ErrorCount, 0u);
        for (const auto& vuid : validation.Vuids)
            EXPECT_FALSE(vuid.IsError) << vuid.Vuid << ": " << vuid.FirstMessage;
        m_Device.reset();
    }

    void CreateResources()
    {
        TextureDesc texture{};
        texture.width = kWidth;
        texture.height = kWidth;
        texture.mipLevels = kMipCount;
        texture.arrayLayers = kLayerCount;
        texture.format = static_cast<uint32_t>(TextureFormat::RGBA8_UNORM);
        texture.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        m_Texture = m_Device->CreateTexture(texture);
        ASSERT_TRUE(m_Texture.IsValid());

        BufferDesc output{};
        output.size = kOutputBytes;
        output.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc);
        output.memoryUsage = BufferMemoryUsage::DeviceLocal;
        m_Output = m_Device->CreateBuffer(output);
        m_Readback = m_Device->CreateReadbackBuffer(output.size);
        ASSERT_TRUE(m_Output.IsValid());
        ASSERT_TRUE(m_Readback.IsValid());

        DescriptorSetLayoutDesc layout{};
        layout.bindings.push_back({0, DescriptorType::CombinedImageSampler, 1, VK_SHADER_STAGE_COMPUTE_BIT});
        layout.bindings.push_back({1, DescriptorType::StorageBuffer, 1, VK_SHADER_STAGE_COMPUTE_BIT});
        PipelineDesc pipeline{};
        pipeline.type = PipelineType::Compute;
        pipeline.computeShader = Tests::ReadSpirvBytes("texture_upload_readback.comp.spv");
        ASSERT_FALSE(pipeline.computeShader.empty());
        pipeline.pushConstantSize = 4 * sizeof(uint32_t);
        pipeline.descriptorSetLayouts.push_back(layout);
        m_Pipeline = m_Device->CreatePipeline(pipeline);
        ASSERT_TRUE(m_Pipeline.IsValid());
        m_Sampler = m_Device->CreateSampler(SamplerDesc{});
        ASSERT_TRUE(m_Sampler.IsValid());
        DescriptorSetDesc descriptor{};
        descriptor.layout = layout;
        descriptor.transient = false;
        m_Descriptor = m_Device->CreateDescriptorSet(descriptor);
        ASSERT_TRUE(m_Descriptor.IsValid());
        m_Device->UpdateCombinedImageSamplerBinding(m_Descriptor, 0, m_Texture, m_Sampler);
        m_Device->UpdateStorageBufferBinding(m_Descriptor, 1, m_Output, 0, output.size);
        m_Completion = m_Device->CreateTimelineSemaphore();
        ASSERT_TRUE(m_Completion.IsValid());
    }

    void RecordReadback(CommandList& commands)
    {
        commands.Begin();
        commands.Barrier(ResourceBarrier::CreateBufferBarrier(m_Output, ResourceState::CopySource,
                                                              ResourceState::UnorderedAccess));
        commands.SetPipeline(m_Pipeline);
        commands.BindDescriptorSet(0, m_Descriptor, m_Pipeline);
        uint32_t offset = 0;
        for (uint32_t mip = 0; mip < kMipCount; ++mip)
        {
            const uint32_t width = kWidth >> mip;
            // Four uints match the compute shader's push-constant layout.
            const std::array<uint32_t, 4> parameters{mip, width, width, offset};
            commands.SetPushConstants(parameters);
            commands.Dispatch(1, 1, kLayerCount);
            // Shader-access validation tracks the whole storage-buffer descriptor.
            if (mip + 1 < kMipCount)
                commands.Barrier(ResourceBarrier::CreateBufferBarrier(m_Output, ResourceState::UnorderedAccess,
                                                                      ResourceState::UnorderedAccess));
            offset += kLayerCount * width * width;
        }
        commands.Barrier(ResourceBarrier::CreateBufferBarrier(m_Output, ResourceState::UnorderedAccess,
                                                              ResourceState::CopySource));
        commands.CopyBuffer(m_Output, m_Readback, kOutputBytes);
        VkMemoryBarrier hostRead{};
        hostRead.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        hostRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        hostRead.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(static_cast<VulkanCommandList&>(commands).GetVkCommandBuffer(),
                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &hostRead, 0, nullptr, 0, nullptr);
        commands.End();
    }

    // The texels of the upload with `salt`, in the order of the readback and of the staging buffer.
    static std::vector<uint32_t> Texels(uint32_t salt)
    {
        std::vector<uint32_t> texels;
        texels.reserve(kPixelCount);
        for (uint32_t mip = 0; mip < kMipCount; ++mip)
            for (uint32_t layer = 0; layer < kLayerCount; ++layer)
                for (uint32_t y = 0; y < kWidth >> mip; ++y)
                    for (uint32_t x = 0; x < kWidth >> mip; ++x)
                        texels.push_back(Pixel(x, y, mip, layer, salt));
        return texels;
    }

    void ExpectReadback(uint32_t salt)
    {
        const std::vector<uint32_t> expected = Texels(salt);
        const auto* actual = static_cast<const uint32_t*>(m_Device->MapBuffer(m_Readback));
        ASSERT_NE(actual, nullptr);
        for (size_t pixel = 0; pixel < expected.size(); ++pixel)
            EXPECT_EQ(actual[pixel], expected[pixel]) << "pixel " << pixel;
        m_Device->UnmapBuffer(m_Readback);
    }

    static constexpr size_t kOutputBytes = kPixelCount * sizeof(uint32_t);
    Tests::ScopedEnvVar m_ValidationAssert{"GE_VK_VALIDATION_ASSERT", "0"};
    Tests::ScopedEnvVar m_SyncValidation{"GE_VK_SYNC_VALIDATION", "1"};
    // Shader-access synchronization checks require ordinary descriptor sets.
    Tests::ScopedEnvVar m_CaptureCompat{"GE_VK_CAPTURE_COMPAT", "1"};
    Tests::ScopedEnvVar m_ShaderAccessValidation{"VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC", "1"};
    std::unique_ptr<IDevice> m_Device;
    TextureHandle m_Texture{};
    BufferHandle m_Output{};
    BufferHandle m_Readback{};
    SamplerHandle m_Sampler{};
    PipelineHandle m_Pipeline{};
    DescriptorSetHandle m_Descriptor{};
    SemaphoreHandle m_Completion{};
};

class TextureUploadSynchronization : public TextureUploadReadback, public ::testing::WithParamInterface<bool>
{
};

TEST_P(TextureUploadSynchronization, GraphicsSamplesEveryUploadedMipAndLayerWithoutIdleDrain)
{
    ASSERT_NO_FATAL_FAILURE(CreateResources());
    std::array<std::vector<uint32_t>, kMipCount * kLayerCount> source;
    std::vector<IDevice::TextureUploadRequest> requests;
    for (uint32_t mip = 0; mip < kMipCount; ++mip)
    {
        const uint32_t width = kWidth >> mip;
        for (uint32_t layer = 0; layer < kLayerCount; ++layer)
        {
            auto& pixels = source[mip * kLayerCount + layer];
            const uint32_t rowLength = width + 4;
            pixels.assign(rowLength * width, 0xdeadbeefu);
            for (uint32_t y = 0; y < width; ++y)
                for (uint32_t x = 0; x < width; ++x)
                    pixels[y * rowLength + x] = Pixel(x, y, mip, layer);
            requests.push_back({m_Texture, pixels.data(), width, width,
                                rowLength * sizeof(uint32_t), mip, layer});
        }
    }
    // A repeated subresource also checks the pre-copy barrier on a subresource this list already uploaded.
    requests.push_back(requests.front());

    const uint64_t beforeInstrument = m_Device->GetIdleDrainCount();
    m_Device->WaitForIdle();
    const uint64_t idleDrains = m_Device->GetIdleDrainCount();
    ASSERT_EQ(idleDrains, beforeInstrument + 1);
    const IDevice::GpuSyncToken uploaded = m_Device->SubmitTextureUploads(requests.data(),
                                                                          static_cast<uint32_t>(requests.size()));
    ASSERT_TRUE(uploaded.IsValid());
    if (GetParam())
    {
        ASSERT_TRUE(m_Device->WaitGpuSyncToken(uploaded, kTimeoutNanoseconds));
    }
    for (auto& pixels : source)
        std::fill(pixels.begin(), pixels.end(), 0u);

    auto commands = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
    ASSERT_NE(commands, nullptr);
    RecordReadback(*commands);
    ASSERT_TRUE(m_Device->QueueSubmit(IDevice::QueueType::Graphics, {commands.get()},
                                      {{uploaded.sem, uploaded.value}}, {{m_Completion, 1}}));
    ASSERT_TRUE(m_Device->WaitTimelineSemaphoreValue(m_Completion, 1, kTimeoutNanoseconds));
    EXPECT_EQ(m_Device->QueryGpuSyncToken(uploaded), IDevice::GpuSyncStatus::Complete);
    EXPECT_EQ(m_Device->GetIdleDrainCount(), idleDrains);
    ExpectReadback(0);
}

INSTANTIATE_TEST_SUITE_P(HostAndQueueWaits, TextureUploadSynchronization, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& info)
                         { return info.param ? "HostThenQueueWait" : "QueueWait"; });

// A texture upload records its copies and barriers on a graphics list outside the render graph, as the engine's texture
// services do. The graph orders only the accesses that its passes declare, so the device orders the upload for compute.
class ComputeReadsGraphicsUpload : public TextureUploadReadback
{
  protected:
    void SetUp() override
    {
        TextureUploadReadback::SetUp();
        if (IsSkipped())
            return;
        const uint32_t compute = m_Device->GetComputeQueueFamilyIndex();
        if (compute == m_Device->GetGraphicsQueueFamilyIndex() || compute == m_Device->GetTransferQueueFamilyIndex())
            GTEST_SKIP() << "Three queue families are required: graphics, compute and transfer";
        ASSERT_NO_FATAL_FAILURE(CreateResources());
    }

    void TearDown() override
    {
        if (m_Device)
            m_Device->WaitForIdle();
        m_Lists.clear();
        for (const BufferHandle staging : m_Staging)
            m_Device->DestroyBuffer(staging);
        TextureUploadReadback::TearDown();
    }

    CommandList& NewList(IDevice::QueueType queue)
    {
        m_Lists.push_back(m_Device->CreateCommandList(queue));
        return *m_Lists.back();
    }

    BufferHandle NewStaging(uint32_t salt)
    {
        const std::vector<uint32_t> texels = Texels(salt);
        BufferDesc staging{};
        staging.size = kOutputBytes;
        staging.usage = static_cast<uint32_t>(BufferUsage::TransferSrc);
        staging.memoryUsage = BufferMemoryUsage::Upload;
        m_Staging.push_back(m_Device->CreateBuffer(staging));
        m_Device->UpdateBuffer(m_Staging.back(), 0, kOutputBytes, texels.data());
        return m_Staging.back();
    }

    // Copies the subresources [first, last) of the staging buffer's order: the layers of mip 0, then those of mip 1.
    void RecordCopies(CommandList& list, BufferHandle staging, uint32_t first, uint32_t last,
                      ResourceState current = ResourceState::Undefined)
    {
        size_t offset = 0;
        for (uint32_t index = 0; index < last; ++index)
        {
            const uint32_t mip = index / kLayerCount;
            const uint32_t width = kWidth >> mip;
            if (index >= first)
                list.CopyBufferToTextureSubresource(staging, m_Texture, mip, index % kLayerCount, width, width, offset,
                                                    width * sizeof(uint32_t), 1, 0, 0, 0, current);
            offset += width * width * sizeof(uint32_t);
        }
    }

    void RecordLastTransition(CommandList& list)
    {
        list.Barrier(ResourceBarrier::CreateTextureBarrier(m_Texture, ResourceState::CopyDest,
                                                           ResourceState::ShaderResource, 0, kMipCount, 0,
                                                           kLayerCount));
    }

    CommandList& RecordUpload(uint32_t salt, ResourceState current = ResourceState::Undefined)
    {
        const BufferHandle staging = NewStaging(salt);
        CommandList& list = NewList(IDevice::QueueType::Graphics);
        list.Begin();
        RecordCopies(list, staging, 0, kSubresourceCount, current);
        RecordLastTransition(list);
        list.End();
        return list;
    }

    // Submits `list` on the compute queue as the render graph does. The token completes with it.
    IDevice::GpuSyncToken SubmitCompute(CommandList& list)
    {
        const IDevice::GpuSyncToken done{m_Completion, ++m_CompletionValue};
        EXPECT_TRUE(m_Device->QueueSubmit(IDevice::QueueType::Compute, {&list}, {}, {{done.sem, done.value}}));
        return done;
    }

    IDevice::GpuSyncToken SubmitEmptyCompute()
    {
        CommandList& list = NewList(IDevice::QueueType::Compute);
        list.Begin();
        list.End();
        return SubmitCompute(list);
    }

    void ExpectReadWaitsFor(HeldGraphicsQueue& held, const IDevice::GpuSyncToken& read, uint32_t salt)
    {
        EXPECT_FALSE(m_Device->WaitGpuSyncToken(read, kHeldNanoseconds)) << "compute read before the upload";
        held.Release();
        ASSERT_TRUE(m_Device->WaitGpuSyncToken(read, kTimeoutNanoseconds));
        ExpectReadback(salt);
    }

    static constexpr uint32_t kSubresourceCount = kMipCount * kLayerCount;
    std::vector<std::unique_ptr<CommandList>> m_Lists;
    std::vector<BufferHandle> m_Staging;
    uint64_t m_CompletionValue = 0;
};

// The control: the host waits for the upload, so the texels are right without a wait on the compute queue.
TEST_F(ComputeReadsGraphicsUpload, AnUploadThatTheHostWaitedForIsWhole)
{
    constexpr uint32_t kSalt = 1;
    m_Device->ExecuteCommandLists({&RecordUpload(kSalt)});
    ASSERT_TRUE(m_Device->WaitGpuSyncToken(m_Device->LastGraphicsSubmissionToken(), kTimeoutNanoseconds));
    CommandList& read = NewList(IDevice::QueueType::Compute);
    RecordReadback(read);
    ASSERT_TRUE(m_Device->WaitGpuSyncToken(SubmitCompute(read), kTimeoutNanoseconds));
    ExpectReadback(kSalt);
}

TEST_F(ComputeReadsGraphicsUpload, AComputeSubmitWaitsForTheUploadBeforeIt)
{
    constexpr uint32_t kSalt = 2;
    HeldGraphicsQueue held(*m_Device);
    m_Device->ExecuteCommandLists({&RecordUpload(kSalt)});
    CommandList& read = NewList(IDevice::QueueType::Compute);
    RecordReadback(read);
    ExpectReadWaitsFor(held, SubmitCompute(read), kSalt);
}

// The order of the submits decides, and not the order in which the lists were recorded.
TEST_F(ComputeReadsGraphicsUpload, AComputeListThatWasRecordedBeforeTheUploadWaitsForIt)
{
    constexpr uint32_t kSalt = 3;
    CommandList& read = NewList(IDevice::QueueType::Compute);
    RecordReadback(read);
    HeldGraphicsQueue held(*m_Device);
    m_Device->ExecuteCommandLists({&RecordUpload(kSalt)});
    ExpectReadWaitsFor(held, SubmitCompute(read), kSalt);
}

TEST_F(ComputeReadsGraphicsUpload, AnImmediateComputeSubmitWaitsForTheUploadBeforeIt)
{
    constexpr uint32_t kSalt = 4;
    HeldGraphicsQueue held(*m_Device);
    m_Device->ExecuteCommandLists({&RecordUpload(kSalt)});
    CommandList& read = NewList(IDevice::QueueType::Compute);
    RecordReadback(read);
    m_Device->ExecuteCommandLists({&read});
    ExpectReadWaitsFor(held, SubmitEmptyCompute(), kSalt);
}

TEST_F(ComputeReadsGraphicsUpload, AnUploadAndItsReadInOneCallKeepTheirOrder)
{
    constexpr uint32_t kSalt = 5;
    CommandList& read = NewList(IDevice::QueueType::Compute);
    RecordReadback(read);
    HeldGraphicsQueue held(*m_Device);
    m_Device->ExecuteCommandLists({&read, &RecordUpload(kSalt)});
    ExpectReadWaitsFor(held, SubmitEmptyCompute(), kSalt);
}

// The first submit of the upload is done and its last copy is not.
TEST_F(ComputeReadsGraphicsUpload, AComputeSubmitWaitsForAnUploadWhoseLastCopyIsInASecondSubmit)
{
    constexpr uint32_t kSalt = 6;
    const BufferHandle staging = NewStaging(kSalt);
    CommandList& first = NewList(IDevice::QueueType::Graphics);
    first.Begin();
    RecordCopies(first, staging, 0, kSubresourceCount - 1);
    first.End();
    CommandList& second = NewList(IDevice::QueueType::Graphics);
    second.Begin();
    RecordCopies(second, staging, kSubresourceCount - 1, kSubresourceCount);
    RecordLastTransition(second);
    second.End();
    m_Device->ExecuteCommandLists({&first});
    HeldGraphicsQueue held(*m_Device);
    m_Device->ExecuteCommandLists({&second});
    CommandList& read = NewList(IDevice::QueueType::Compute);
    RecordReadback(read);
    ExpectReadWaitsFor(held, SubmitCompute(read), kSalt);
}

// The copies are done, and the texture is not in the layout that the shader reads.
TEST_F(ComputeReadsGraphicsUpload, AComputeSubmitWaitsForAnUploadWhoseLastTransitionIsInASecondSubmit)
{
    constexpr uint32_t kSalt = 7;
    const BufferHandle staging = NewStaging(kSalt);
    CommandList& copies = NewList(IDevice::QueueType::Graphics);
    copies.Begin();
    RecordCopies(copies, staging, 0, kSubresourceCount);
    copies.End();
    CommandList& transition = NewList(IDevice::QueueType::Graphics);
    transition.Begin();
    RecordLastTransition(transition);
    transition.End();
    m_Device->ExecuteCommandLists({&copies});
    HeldGraphicsQueue held(*m_Device);
    m_Device->ExecuteCommandLists({&transition});
    CommandList& read = NewList(IDevice::QueueType::Compute);
    RecordReadback(read);
    ExpectReadWaitsFor(held, SubmitCompute(read), kSalt);
}

// Two frames in flight: the compute submit of the first frame takes the wait, and the second frame reads. A wait covers
// every later submit of its queue.
TEST_F(ComputeReadsGraphicsUpload, ALaterComputeSubmitIsBehindTheWaitOfTheFirst)
{
    constexpr uint32_t kSalt = 8;
    HeldGraphicsQueue held(*m_Device);
    m_Device->ExecuteCommandLists({&RecordUpload(kSalt)});
    SubmitEmptyCompute();
    CommandList& read = NewList(IDevice::QueueType::Compute);
    RecordReadback(read);
    ExpectReadWaitsFor(held, SubmitCompute(read), kSalt);
}

// A video writes its texture once for each of its frames. Each upload holds the next compute submit. Without a new upload
// a compute submit runs while the graphics queue is held, also after a graphics submit that touches no texture.
TEST_F(ComputeReadsGraphicsUpload, EachUploadHoldsOneComputeSubmitAndNoUploadHoldsNone)
{
    constexpr uint32_t kFirstSalt = 9;
    constexpr uint32_t kVideoFrames = 3;
    for (uint32_t frame = 0; frame < kVideoFrames; ++frame)
    {
        SCOPED_TRACE(frame);
        {
            HeldGraphicsQueue held(*m_Device);
            m_Device->ExecuteCommandLists(
                {&RecordUpload(kFirstSalt + frame, frame == 0 ? ResourceState::Undefined : ResourceState::ShaderResource)});
            CommandList& read = NewList(IDevice::QueueType::Compute);
            RecordReadback(read);
            ASSERT_NO_FATAL_FAILURE(ExpectReadWaitsFor(held, SubmitCompute(read), kFirstSalt + frame));
        }
        HeldGraphicsQueue held(*m_Device);
        CommandList& noTexture = NewList(IDevice::QueueType::Graphics);
        noTexture.Begin();
        noTexture.End();
        m_Device->ExecuteCommandLists({&noTexture});
        EXPECT_TRUE(m_Device->WaitGpuSyncToken(SubmitEmptyCompute(), kTimeoutNanoseconds))
            << "a compute submit without a new upload waits for the graphics queue";
    }
}
