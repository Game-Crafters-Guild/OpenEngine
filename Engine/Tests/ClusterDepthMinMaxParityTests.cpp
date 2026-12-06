// GPU-executed parity test for the per-tile depth min/max reduction
// (cluster_depth_minmax.comp), packaged at 32, 16 and 8 threads per axis: the
// DepthMinMax pass runs the largest a device's workgroup limit allows (a phone's
// WebGPU grants 256 invocations, not 1024), each thread reading a square block of
// the 32x32 tile. Every size must write the same (Zmin, Zmax) per tile: the one
// the CPU finds over the tile's pixels, and (UINT_MAX, 0) for a tile that shows
// sky (depth 0).

#include <gtest/gtest.h>

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Source/Materials/Shader/SpirvInstructions.h"

#include "TestDeviceHelper.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;

namespace
{

// Not multiples of 32, so the right and bottom tiles are partial.
constexpr uint32_t kWidth = 70;
constexpr uint32_t kHeight = 45;
constexpr uint32_t kTileSize = 32;
constexpr uint32_t kTilesX = (kWidth + kTileSize - 1) / kTileSize;
constexpr uint32_t kTilesY = (kHeight + kTileSize - 1) / kTileSize;

// Reverse-Z depth: opaque pixels in (0, 1], sky 0. The bottom-right tile is all sky; the top middle tile
// shows sky between its opaque pixels.
std::vector<float> FixtureDepth()
{
    std::vector<float> depth(kWidth * kHeight);
    uint32_t state = 0x9E3779B9u;
    for (uint32_t y = 0; y < kHeight; ++y)
    {
        for (uint32_t x = 0; x < kWidth; ++x)
        {
            state = state * 1664525u + 1013904223u;
            const bool topMiddleTile = x >= kTileSize && x < 2 * kTileSize && y < kTileSize;
            const bool sky = (x >= 2 * kTileSize && y >= kTileSize) || (topMiddleTile && (state >> 28) == 0u);
            depth[y * kWidth + x] = sky ? ReverseZ::kClearFar : static_cast<float>((state >> 8) % 1000000u + 1u) / 1000000.0f;
        }
    }
    return depth;
}

// (asuint(Zmin), asuint(Zmax)) per tile, row-major, as the kernel writes it: (UINT_MAX, 0) for a tile
// that shows sky.
std::vector<std::array<uint32_t, 2>> ReferenceTiles(const std::vector<float>& depth)
{
    std::vector<std::array<uint32_t, 2>> tiles(kTilesX * kTilesY, {0xFFFFFFFFu, 0u});
    std::vector<bool> showsSky(tiles.size(), false);
    for (uint32_t y = 0; y < kHeight; ++y)
    {
        for (uint32_t x = 0; x < kWidth; ++x)
        {
            const float d = depth[y * kWidth + x];
            const size_t tile = (y / kTileSize) * kTilesX + x / kTileSize;
            if (d <= ReverseZ::kClearFar)
            {
                showsSky[tile] = true;
                continue;
            }
            const uint32_t bits = std::bit_cast<uint32_t>(d);
            tiles[tile][0] = std::min(tiles[tile][0], bits);
            tiles[tile][1] = std::max(tiles[tile][1], bits);
        }
    }
    for (size_t tile = 0; tile < tiles.size(); ++tile)
    {
        if (showsSky[tile])
            tiles[tile] = {0xFFFFFFFFu, 0u};
    }
    return tiles;
}

// The LocalSize a SPIR-V compute module declares.
std::optional<std::array<uint32_t, 3>> SpirvLocalSize(const std::vector<uint8_t>& bytes)
{
    const std::optional<std::vector<uint32_t>> words = ReadSpirvWords(bytes);
    if (!words)
        return std::nullopt;
    const std::optional<std::span<const uint32_t>> localSize =
        SpirvExecutionModeOperands(*words, Spirv::kExecutionModeLocalSize);
    if (!localSize || localSize->size() != 3u)
        return std::nullopt;
    return std::array<uint32_t, 3>{(*localSize)[0], (*localSize)[1], (*localSize)[2]};
}

std::vector<uint8_t> LoadKernel(const char* package)
{
    ShaderPackage pkg{};
    std::string err;
    if (!LoadShaderPkg(package, ShaderSourceKind::SpirV, pkg, &err))
        return {};
    const auto itCs = pkg.stageBytes.find("cs");
    return itCs == pkg.stageBytes.end() ? std::vector<uint8_t>{} : itCs->second;
}

// Runs `kernel` over the fixture and reads back the tiles.
std::vector<std::array<uint32_t, 2>> RunKernel(IDevice& device, const std::vector<uint8_t>& kernel,
                                               const std::vector<float>& depth)
{
    DescriptorSetLayoutDesc layout{};
    const DescriptorType types[2] = {DescriptorType::CombinedImageSampler, DescriptorType::StorageBuffer};
    for (uint32_t binding = 0; binding < 2; ++binding)
    {
        DescriptorBinding b{};
        b.binding = binding;
        b.type = types[binding];
        b.count = 1;
        b.shaderStages = kShaderStageCompute;
        layout.bindings.push_back(b);
    }
    ComputePipelineDesc pipelineDesc{};
    pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(kernel);
    pipelineDesc.DescriptorSetLayouts.push_back(device.InternDescriptorSetLayout(layout));
    pipelineDesc.DebugName = "ClusterDepthMinMaxParityTest";
    const PipelineHandle pipeline = device.GetOrCreateComputePipeline(device.InternComputePipeline(pipelineDesc));
    EXPECT_TRUE(pipeline.IsValid());
    const SamplerHandle sampler = device.CreateSampler(SamplerDesc::PointClamp("ClusterDepthMinMaxParityTest"));

    TextureDesc td{};
    td.width = kWidth;
    td.height = kHeight;
    td.depth = td.mipLevels = td.sampleCount = td.arrayLayers = 1;
    // The kernel samples depth as a float; a buffer copy into a depth-format image writes
    // nothing on Vulkan (the copy's aspect is colour), so the fixture is a colour image.
    td.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    td.debugName = "ClusterDepthMinMaxParityTest.Depth";
    const TextureHandle texture = device.CreateTexture(td);

    BufferDesc uploadDesc{};
    uploadDesc.size = depth.size() * sizeof(float);
    uploadDesc.usage = static_cast<uint32_t>(BufferUsage::TransferSrc);
    uploadDesc.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle upload = device.CreateBuffer(uploadDesc);
    constexpr uint64_t kResultBytes = kTilesX * kTilesY * 2 * sizeof(uint32_t);
    BufferDesc resultDesc{};
    resultDesc.size = kResultBytes;
    resultDesc.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferDst);
    resultDesc.memoryUsage = BufferMemoryUsage::Readback;
    const BufferHandle result = device.CreateBuffer(resultDesc);
    std::memcpy(device.MapBuffer(upload), depth.data(), uploadDesc.size);
    device.UnmapBuffer(upload);

    DescriptorSetDesc setDesc{};
    setDesc.layout = layout;
    const DescriptorSetHandle set = device.CreateDescriptorSet(setDesc);
    device.UpdateCombinedImageSamplerBinding(set, 0, texture, sampler);
    device.UpdateStorageBufferBinding(set, 1, result, 0, kResultBytes);

    auto commands = device.CreateCommandList(IDevice::QueueType::Graphics);
    commands->Begin();
    commands->CopyBufferToTextureSubresource(upload, texture, 0, 0, kWidth, kHeight);
    commands->Barrier(
        ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopyDest, ResourceState::ShaderResource));
    commands->FillBuffer(result, 0, kResultBytes, 0xDEADBEEFu);
    commands->Barrier(
        ResourceBarrier::CreateBufferBarrier(result, ResourceState::CopyDest, ResourceState::UnorderedAccess));
    commands->SetPipeline(pipeline);
    commands->BindDescriptorSet(0, set, pipeline);
    commands->Dispatch(kTilesX, kTilesY, 1);
    commands->End();
    device.ExecuteCommandLists({commands.get()});
    device.WaitForIdle();

    std::vector<std::array<uint32_t, 2>> tiles(kTilesX * kTilesY);
    std::memcpy(tiles.data(), device.MapBuffer(result), kResultBytes);
    device.UnmapBuffer(result);

    device.DestroyDescriptorSet(set);
    device.DestroyBuffer(result);
    device.DestroyBuffer(upload);
    device.DestroyTexture(texture);
    device.DestroySampler(sampler);
    return tiles;
}

} // namespace

TEST(ClusterDepthMinMaxParity, EveryWorkgroupSizeWritesTheSameTiles)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    const std::vector<float> depth = FixtureDepth();
    const std::vector<std::array<uint32_t, 2>> expected = ReferenceTiles(depth);
    ASSERT_EQ(expected.back()[0], 0xFFFFFFFFu) << "the all-sky tile is not in the fixture";
    ASSERT_EQ(expected[1][0], 0xFFFFFFFFu) << "the tile that shows sky is not in the fixture";
    ASSERT_NE(expected[0][0], 0xFFFFFFFFu) << "the fixture has no tile without sky";
    struct Size
    {
        const char* Package;
        uint32_t Threads;
    };
    for (const Size size : {Size{"Shaders/cluster_depth_minmax.shaderpkg", 32},
                            Size{"Shaders/cluster_depth_minmax_t16.shaderpkg", 16},
                            Size{"Shaders/cluster_depth_minmax_t8.shaderpkg", 8}})
    {
        const std::vector<uint8_t> kernel = LoadKernel(size.Package);
        ASSERT_FALSE(kernel.empty()) << size.Package << " is not staged";
        const std::optional<std::array<uint32_t, 3>> local = SpirvLocalSize(kernel);
        ASSERT_TRUE(local.has_value()) << size.Package;
        EXPECT_EQ(*local, (std::array<uint32_t, 3>{size.Threads, size.Threads, 1u})) << size.Package;
        const std::vector<std::array<uint32_t, 2>> tiles = RunKernel(*device, kernel, depth);
        for (size_t tile = 0; tile < expected.size(); ++tile)
            EXPECT_EQ(tiles[tile], expected[tile]) << size.Package << ", tile " << tile;
    }
}

// Grass that writes its depth in the colour pass is not in the copy the bounds come from: blade tips over a crest
// leave sky there, behind the nearer crest of the same tile. The tile must report no far bound, or the light cull
// drops the slices of the tips and the lights that reach only them.
TEST(ClusterDepthMinMax, ATileThatShowsSkyReportsNoFarBound)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    const std::vector<uint8_t> kernel = LoadKernel("Shaders/cluster_depth_minmax.shaderpkg");
    ASSERT_FALSE(kernel.empty()) << "Shaders/cluster_depth_minmax.shaderpkg is not staged";

    constexpr float kCrest = 0.5f;
    constexpr float kTips = 0.1f; // reverse-Z: farther than the crest
    std::vector<float> withHeads(kWidth * kHeight, kCrest);
    for (uint32_t y = 0; y < kTileSize / 2; ++y)
    {
        for (uint32_t x = 0; x < kTileSize; ++x)
            withHeads[y * kWidth + x] = kTips;
    }
    std::vector<float> colourPass = withHeads;
    std::replace(colourPass.begin(), colourPass.end(), kTips, ReverseZ::kClearFar);

    EXPECT_EQ(RunKernel(*device, kernel, withHeads)[0],
              (std::array<uint32_t, 2>{std::bit_cast<uint32_t>(kTips), std::bit_cast<uint32_t>(kCrest)}))
        << "with the heads in the copy, the far bound is at the tips";
    EXPECT_EQ(RunKernel(*device, kernel, colourPass)[0], (std::array<uint32_t, 2>{0xFFFFFFFFu, 0u}))
        << "without the heads, the far bound must not be the crest in front of the tips";
}
