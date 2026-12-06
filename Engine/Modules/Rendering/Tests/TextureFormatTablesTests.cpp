// The two per-format tables the engine keeps — the texel size used to size
// copies and barriers (BytesPerPixel) and the human name used by diagnostics
// (ToString) — must agree on which formats exist. A format the engine can size
// but cannot name reads as "Unknown" in every capture, log and profiler row;
// a format it can name but not size fails readback with a bogus "block
// compressed" diagnosis. Neither table can be reviewed against the enum by eye,
// so pin the agreement. A format whose backend rows a device must prove also
// gets a round trip through that device here.

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/DeviceFormatting.h"
#include "ScopedEnvVar.h"
#include "TestGlslCompile.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using GameEngine::Rendering::BytesPerPixel;
using GameEngine::Rendering::ComputeTightCopyRows;
using GameEngine::Rendering::IsBlockCompressedFormat;
using GameEngine::Rendering::IsDepthFormat;
using GameEngine::Rendering::TextureFormat;
using GameEngine::Rendering::TightCopyRows;
using GameEngine::Rendering::ToString;

namespace
{
// Every enumerator, listed explicitly: a range-based scan over the underlying
// integers would silently pass over gaps and could not distinguish a real
// enumerator from an unused value.
const std::vector<TextureFormat>& AllFormats()
{
    static const std::vector<TextureFormat> kAll = {
        TextureFormat::RGBA8_UNORM,      TextureFormat::RGBA8_SRGB,
        TextureFormat::BGRA8_UNORM,      TextureFormat::BGRA8_SRGB,
        TextureFormat::R8_UINT,          TextureFormat::R8_SINT,
        TextureFormat::R8G8_UINT,        TextureFormat::R8G8_SINT,
        TextureFormat::RGBA8_UINT,       TextureFormat::RGBA8_SINT,
        TextureFormat::R16_UINT,         TextureFormat::R16_SINT,
        TextureFormat::R16G16_UINT,      TextureFormat::R16G16_SINT,
        TextureFormat::RGBA16_UINT,      TextureFormat::RGBA16_SINT,
        TextureFormat::R32_UINT,         TextureFormat::R32_SINT,
        TextureFormat::R32G32_UINT,      TextureFormat::R32G32_SINT,
        TextureFormat::R32G32B32_UINT,   TextureFormat::R32G32B32_SINT,
        TextureFormat::RGBA32_UINT,      TextureFormat::RGBA32_SINT,
        TextureFormat::R32G32B32A32_FLOAT, TextureFormat::R16G16B16A16_FLOAT,
        TextureFormat::R16G16B16A16_UNORM, TextureFormat::R11G11B10_FLOAT,
        TextureFormat::RGB10A2_UNORM,    TextureFormat::R16_FLOAT,
        TextureFormat::R16G16_FLOAT,     TextureFormat::R32_FLOAT,
        TextureFormat::R8_UNORM,         TextureFormat::R8G8_UNORM,
        TextureFormat::D32_FLOAT,        TextureFormat::D24_UNORM_S8_UINT,
        TextureFormat::D32_SFLOAT_S8_UINT, TextureFormat::R16_UNORM,
    };
    return kAll;
}

#if RENDERING_HAS_SHADERC
// Writes push constant value [x] to texel x of a 4x1 r16 storage image.
constexpr const char* kWriteR16Shader = R"(#version 450
layout(local_size_x = 4) in;
layout(set = 0, binding = 0, r16) uniform writeonly image2D uOut;
layout(push_constant) uniform Values { vec4 uValues; };
void main()
{
    const uint x = gl_GlobalInvocationID.x;
    imageStore(uOut, ivec2(x, 0), vec4(uValues[x]));
}
)";
#endif
} // namespace

// A sizeable format must also be nameable. This is the regression guard for the
// capture path: it reports the format of whatever render-graph resource it read,
// and "Unknown" there is indistinguishable from a genuinely unknown resource.
TEST(TextureFormatTables, EverySizeableFormatHasAName)
{
    for (TextureFormat f : AllFormats())
    {
        const uint32_t bpp = BytesPerPixel(f);
        if (bpp == 0)
            continue; // block-compressed: no linear texel size by design
        EXPECT_STRNE(ToString(f), "Unknown")
            << "format " << static_cast<uint32_t>(f) << " has a texel size (" << bpp
            << " bytes) but no name — diagnostics and captures will report Unknown";
    }
}

// The inverse: a named non-block format must be sizeable, or a readback of it
// fails with a "block-compressed" diagnosis that is simply wrong.
TEST(TextureFormatTables, EveryNamedUncompressedFormatHasATexelSize)
{
    for (TextureFormat f : AllFormats())
    {
        const std::string name = ToString(f);
        if (name.rfind("BC", 0) == 0)
            continue; // block-compressed
        EXPECT_GT(BytesPerPixel(f), 0u)
            << "format " << name << " is named but has no texel size";
    }
}

// Unknown is the sentinel both tables use for "no format": it must stay
// unnameable-as-a-real-format and unsizeable, because the readback path treats a
// zero desc format as absent.
TEST(TextureFormatTables, UnknownIsTheSentinel)
{
    EXPECT_EQ(static_cast<uint32_t>(TextureFormat::Unknown), 0u);
    EXPECT_STREQ(ToString(TextureFormat::Unknown), "Unknown");
    EXPECT_EQ(BytesPerPixel(TextureFormat::Unknown), 0u);
}

// Sizes the capture path depends on directly: the packed 32-bit formats (whose
// absence from a backend-local table sized a buffer barrier past the end of a
// readback buffer) and the narrow formats where a 4-byte fallback overshoots.
TEST(TextureFormatTables, PackedAndNarrowFormatSizes)
{
    EXPECT_EQ(BytesPerPixel(TextureFormat::R11G11B10_FLOAT), 4u);
    EXPECT_EQ(BytesPerPixel(TextureFormat::RGB10A2_UNORM), 4u);
    EXPECT_EQ(BytesPerPixel(TextureFormat::R8_UNORM), 1u);
    EXPECT_EQ(BytesPerPixel(TextureFormat::R16_FLOAT), 2u);
    EXPECT_EQ(BytesPerPixel(TextureFormat::R16_UNORM), 2u);
    EXPECT_EQ(BytesPerPixel(TextureFormat::R32_FLOAT), 4u);
    EXPECT_EQ(BytesPerPixel(TextureFormat::D32_FLOAT), 4u);
    EXPECT_EQ(BytesPerPixel(TextureFormat::R16G16B16A16_FLOAT), 8u);
}

// The rows of a tightly packed buffer-texture copy, which a zero row pitch
// means. A block-compressed row is ceil(width / 4) blocks of the format's block
// size, and a slice is ceil(height / 4) such rows. An uncompressed row is
// `width` texels, and a slice is `height` rows. The Metal copies take a zero
// slice pitch as RowBytes * RowCount, so a RowCount in texel rows puts every
// slice after the first of a multi-slice BC copy four times too far apart.
TEST(TextureFormatTables, TightCopyRowsCountRowsOfBlocks)
{
    const TightCopyRows bc1 = ComputeTightCopyRows(TextureFormat::BC1_UNORM, 10, 6);
    EXPECT_EQ(bc1.RowBytes, 24u); // 3 blocks of 8 bytes
    EXPECT_EQ(bc1.RowCount, 2u);
    const TightCopyRows bc7 = ComputeTightCopyRows(TextureFormat::BC7_UNORM, 5, 3);
    EXPECT_EQ(bc7.RowBytes, 32u); // 2 blocks of 16 bytes
    EXPECT_EQ(bc7.RowCount, 1u);
    const TightCopyRows rgba8 = ComputeTightCopyRows(TextureFormat::RGBA8_UNORM, 5, 3);
    EXPECT_EQ(rgba8.RowBytes, 20u);
    EXPECT_EQ(rgba8.RowCount, 3u);
}

// R16_UNORM comes after the last format, so no stored format number moves. It is one two-byte
// color channel: not depth, not block compressed, and named in diagnostics.
TEST(TextureFormatTables, R16UnormIsAppendedAsOneTwoByteColorChannel)
{
    EXPECT_EQ(static_cast<uint32_t>(TextureFormat::R16_UNORM), static_cast<uint32_t>(TextureFormat::BC6H_UF16) + 1u);
    EXPECT_STREQ(ToString(TextureFormat::R16_UNORM), "R16_UNORM");
    EXPECT_FALSE(IsDepthFormat(TextureFormat::R16_UNORM));
    EXPECT_FALSE(IsBlockCompressedFormat(TextureFormat::R16_UNORM));
    const TightCopyRows rows = ComputeTightCopyRows(TextureFormat::R16_UNORM, 5, 3);
    EXPECT_EQ(rows.RowBytes, 10u);
    EXPECT_EQ(rows.RowCount, 3u);
}

#if RENDERING_HAS_SHADERC
// A compute pass writes 0, 1 and two values between into an R16_UNORM storage image; the copy
// reads each back within one step of 1/65535. The narrow-storage capability is the device's own
// storage answer for all four narrow formats.
TEST(TextureFormatTables, R16UnormStorageImageRoundTripsThroughAComputePass)
{
    using namespace GameEngine::Rendering;
    Tests::ScopedEnvVar validationAssert{"GE_VK_VALIDATION_ASSERT", "0"};
    DeviceDesc deviceDesc{};
    deviceDesc.preferredAPI = GraphicsAPI::Vulkan;
    deviceDesc.enableDebugLayer = true;
    deviceDesc.enableSwapchain = false;
    std::unique_ptr<IDevice> device = DeviceFactory::CreateDevice(deviceDesc);
    if (!device || !device->Initialize(deviceDesc))
        GTEST_SKIP() << "Vulkan device is unavailable";
    const uint32_t storage = static_cast<uint32_t>(TextureUsage::UnorderedAccess);
    bool everyNarrowFormatWritable = true;
    for (TextureFormat narrow : {TextureFormat::R8_UNORM, TextureFormat::R8G8_UNORM, TextureFormat::R16_FLOAT,
                                 TextureFormat::R16_UNORM})
        everyNarrowFormatWritable = everyNarrowFormatWritable && device->IsTextureFormatSupported(narrow, storage);
    EXPECT_EQ(device->GetCapabilities().supportsNarrowStorageFormats, everyNarrowFormatWritable);
    if (!device->GetCapabilities().supportsNarrowStorageFormats)
        GTEST_SKIP() << "RenderingDeviceCapabilities::supportsNarrowStorageFormats is false on this device";

    const TextureUsage usage = TextureUsage::UnorderedAccess | TextureUsage::ShaderResource | TextureUsage::TransferSrc;
    ASSERT_TRUE(device->IsTextureFormatSupported(TextureFormat::R16_UNORM, static_cast<uint32_t>(usage)));

    constexpr uint32_t kWidth = 4;
    const std::array<float, kWidth> values = {0.0f, 1.0f, 0.25f, 0.7f};
    TextureDesc textureDesc{};
    textureDesc.width = kWidth;
    textureDesc.height = 1;
    textureDesc.format = static_cast<uint32_t>(TextureFormat::R16_UNORM);
    textureDesc.usage = static_cast<uint32_t>(usage);
    textureDesc.debugName = "R16UnormRoundTrip.Target";
    const TextureHandle texture = device->CreateTexture(textureDesc);
    ASSERT_TRUE(texture.IsValid());

    DescriptorSetLayoutDesc layout{};
    layout.bindings.push_back({0, DescriptorType::StorageImage, 1, kShaderStageCompute});
    PipelineDesc pipelineDesc{};
    pipelineDesc.type = PipelineType::Compute;
    pipelineDesc.computeShader = Tests::CompileGlsl(kWriteR16Shader, shaderc_compute_shader, "write_r16.comp");
    ASSERT_FALSE(pipelineDesc.computeShader.empty());
    pipelineDesc.pushConstantSize = sizeof(values);
    pipelineDesc.descriptorSetLayouts.push_back(layout);
    pipelineDesc.debugName = "R16UnormRoundTrip.Write";
    const PipelineHandle pipeline = device->CreatePipeline(pipelineDesc);
    ASSERT_TRUE(pipeline.IsValid());
    DescriptorSetDesc setDesc{};
    setDesc.layout = layout;
    setDesc.debugName = "R16UnormRoundTrip.Set";
    const DescriptorSetHandle set = device->CreateDescriptorSet(setDesc);
    ASSERT_TRUE(set.IsValid());
    device->UpdateStorageImageBinding(set, 0, texture);

    const size_t readbackBytes = kWidth * BytesPerPixel(TextureFormat::R16_UNORM);
    const BufferHandle readback = device->CreateReadbackBuffer(readbackBytes, "R16UnormRoundTrip.Readback");
    ASSERT_TRUE(readback.IsValid());
    auto commands = device->CreateCommandList(IDevice::QueueType::Graphics);
    commands->Begin();
    commands->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::Undefined,
                                                            ResourceState::UnorderedAccess));
    commands->SetPipeline(pipeline);
    commands->BindDescriptorSet(0, set, pipeline);
    commands->SetPushConstants(values);
    commands->Dispatch(1, 1, 1);
    commands->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::UnorderedAccess,
                                                            ResourceState::CopySource));
    // This copy sizes its host barrier from BytesPerPixel; CopyTextureToBuffer keeps a table without this format.
    commands->CopyTextureSubresourceToBuffer(texture, 0, 0, readback, kWidth, 1);
    commands->End();
    device->ExecuteCommandLists({commands.get()});
    device->WaitForIdle();

    std::array<uint16_t, kWidth> texels{};
    const void* mapped = device->MapBuffer(readback);
    ASSERT_NE(mapped, nullptr);
    std::memcpy(texels.data(), mapped, readbackBytes);
    device->UnmapBuffer(readback);
    constexpr float kStep = 1.0f / 65535.0f;
    for (uint32_t x = 0; x < kWidth; ++x)
        EXPECT_NEAR(static_cast<float>(texels[x]) * kStep, values[x], kStep) << "texel " << x;

    const ValidationStats validation = device->GetValidationStats();
    EXPECT_EQ(validation.ErrorCount, 0u);
    for (const auto& vuid : validation.Vuids)
        EXPECT_FALSE(vuid.IsError) << vuid.Vuid << ": " << vuid.FirstMessage;
    device->DestroyBuffer(readback);
    device->DestroyDescriptorSet(set);
    device->DestroyPipeline(pipeline);
    device->DestroyTexture(texture);
    device->Shutdown();
}
#endif
