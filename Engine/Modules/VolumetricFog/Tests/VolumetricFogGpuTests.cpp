#include <gtest/gtest.h>

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"

#include "../../Rendering/Tests/SpirvLocalStructs.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{
using Vec4 = std::array<float, 4>;
constexpr uint32_t kSize = 8;
constexpr size_t kVoxelCount = kSize * kSize * kSize;

// The production shaders are dispatched directly, with controlled scene inputs.
// These inputs deliberately exercise nonzero light/atlas indices and local
// volume blending; a test of only light zero would miss a packed-array stride bug.
struct PackedLight
{
    uint32_t meta[4]{};
    Vec4 posRange{}, dirIntensity{}, colorAreaWidth{}, areaParams{}, spotParams{}, areaRight{}, areaUp{};
    int32_t shadowSlots[4]{-1, -1, -1, -1};
};
static_assert(sizeof(PackedLight) == 144);
struct Lights
{
    uint32_t header[4]{2, 0, 0, 0};
    PackedLight lights[2]{};
};
struct LocalVolume
{
    Vec4 centerShape{0, 0, 0.5f, 0};
    Vec4 axisX{1, 0, 0, 2}, axisY{0, 1, 0, 2}, axisZ{0, 0, 1, 2};
    Vec4 params{0, 1, 0.1f, 0};
    Vec4 albedo{1, 1, 1, 0}, emission{};
    Vec4 gradientLow{1, 1, 1, 0}, gradientHigh{1, 1, 1, 0}, extra{};
};
struct Volumes
{
    uint32_t header[4]{2, 0, 0, 0};
    LocalVolume volumes[2]{};
};
struct SpotShadow
{
    float vp[16]{};
    Vec4 params{1, 1, 0, 0}, extra{8, 0.01f, 10, 0};
};
struct PointSlot
{
    float vp[6][16]{};
    Vec4 params{}, extra{};
};
static_assert(sizeof(SpotShadow) == 96);
static_assert(sizeof(PointSlot) == 416);
// The whole ShadowData block of volumetric_fog_light.comp, in vec4s.
constexpr size_t kShadowDataVec4s = 38;

void Identity(float* matrix)
{
    for (int i = 0; i < 16; ++i)
        matrix[i] = i % 5 == 0 ? 1.0f : 0.0f;
}

float DecodeHalf(uint16_t bits)
{
    const int exponent = (bits >> 10) & 31;
    const int mantissa = bits & 1023;
    const float sign = bits & 0x8000 ? -1.0f : 1.0f;
    if (exponent == 31)
        return mantissa ? NAN : sign * INFINITY;
    return sign * (exponent == 0 ? std::ldexp(float(mantissa), -24)
                                : std::ldexp(float(1024 + mantissa), exponent - 25));
}

std::vector<uint8_t> ProductionShader(const char* shader)
{
    const std::string path = std::string(GE_FOG_SHADER_DIR) + "/volumetric_fog_" + shader + ".comp.spv";
    std::ifstream file(path, std::ios::binary);
    std::vector<uint8_t> spv{std::istreambuf_iterator<char>(file), {}};
    if (spv.empty()) throw std::runtime_error("Missing production fog shader: " + path);
    return spv;
}

class VolumetricFogGpu : public ::testing::Test
{
protected:
    void SetUp() override
    {
        DeviceDesc desc{};
#if defined(__APPLE__)
        desc.preferredAPI = GraphicsAPI::Metal;
#else
        desc.preferredAPI = GraphicsAPI::Vulkan;
#endif
        desc.enableSwapchain = false;
        device = DeviceFactory::CreateDevice(desc);
        if (!device || !device->Initialize(desc))
            GTEST_SKIP() << "No headless graphics device available";
        linear = device->CreateSampler(SamplerDesc::MaterialLinearClamp("FogTest.Linear"));
        compare = device->CreateSampler(SamplerDesc::ShadowComparePCF("FogTest.Compare"));
        ASSERT_TRUE(linear.IsValid());
        ASSERT_TRUE(compare.IsValid());
        for (size_t base : {0u, 4u, 23u})
            for (size_t column = 0; column < 4; ++column)
                params[base + column][column] = 1.0f;
        params[8] = params[27] = {0, 0, 1, 0};
        params[9] = {0, 0, -1, 0};
        params[12] = {1, 1, 1, 0.1f};
        params[14] = {0, 100, 0, 1};
        params[18][2] = 1; // orthographic: identity maps [0,1] depth to world Z
        params[19] = {1, 1, 0.92f, 0};
        params[20] = {kSize, kSize, kSize, 0};
        params[21] = {0, 1, kSize, kSize};
        params[29] = {0, 1, 0, 0}; // the irradiance cube's up: +Y, as on a flat planet
        std::array<uint32_t, 256> zeros{};
        zero = Buffer(zeros.data(), sizeof(zeros));
        neutral = VolumeTexture(std::vector<Vec4>(kVoxelCount, {0, 0, 0, 0}));
        white = Pixel({1, 1, 1, 1});
        litSpot = DepthTexture(1, 0);
        litPoint = DepthTexture(12, 0);
        TextureDesc cubeDesc{};
        cubeDesc.width = cubeDesc.height = 2;
        cubeDesc.arrayLayers = 6;
        cubeDesc.flags = TextureCreateFlags::CubeCompatible;
        cubeDesc.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        cubeDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        cube = device->CreateTexture(cubeDesc);
        textures.push_back(cube);
        std::array<Vec4, 4> black{};
        auto upload = Buffer(black.data(), sizeof(black));
        auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        for (uint32_t layer = 0; layer < 6; ++layer)
            cl->CopyBufferToTextureSubresource(upload, cube, 0, layer, 2, 2);
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(cube, ResourceState::CopyDest, ResourceState::ShaderResource));
        Submit(cl.get());
    }

    void TearDown() override
    {
        if (!device)
            return;
        device->WaitForIdle();
        for (auto set : sets)
            device->DestroyDescriptorSet(set);
        for (auto texture : textures)
            device->DestroyTexture(texture);
        for (auto buffer : buffers)
            device->DestroyBuffer(buffer);
        if (linear.IsValid()) device->DestroySampler(linear);
        if (compare.IsValid()) device->DestroySampler(compare);
        device->Shutdown();
    }

    void Submit(CommandList* cl)
    {
        cl->End();
        device->ExecuteCommandLists({cl});
        device->WaitForIdle();
    }

    BufferHandle Buffer(const void* data, size_t bytes)
    {
        BufferDesc desc{};
        desc.size = bytes;
        desc.usage = static_cast<uint32_t>(BufferUsage::Uniform | BufferUsage::Storage | BufferUsage::TransferSrc);
        desc.memoryUsage = BufferMemoryUsage::Upload;
        auto buffer = device->CreateBuffer(desc);
        if (!buffer.IsValid()) throw std::runtime_error("Fog test buffer allocation failed");
        buffers.push_back(buffer);
        device->UpdateBuffer(buffer, 0, bytes, data);
        return buffer;
    }

    TextureHandle NewVolume(TextureFormat format)
    {
        TextureDesc desc{};
        desc.width = width;
        desc.height = height;
        desc.depth = depth;
        desc.format = static_cast<uint32_t>(format);
        desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::UnorderedAccess |
                                           TextureUsage::TransferDst | TextureUsage::TransferSrc);
        auto texture = device->CreateTexture(desc);
        if (!texture.IsValid()) throw std::runtime_error("Fog test volume allocation failed");
        textures.push_back(texture);
        return texture;
    }

    TextureHandle VolumeTexture(const std::vector<Vec4>& pixels)
    {
        auto texture = NewVolume(TextureFormat::R32G32B32A32_FLOAT);
        auto upload = Buffer(pixels.data(), pixels.size() * sizeof(Vec4));
        auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->CopyBufferToTextureSubresource(upload, texture, 0, 0, width, height, 0,
                                           width * sizeof(Vec4), depth, width * height * sizeof(Vec4));
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopyDest, ResourceState::ShaderResource));
        Submit(cl.get());
        return texture;
    }

    TextureHandle Pixel(const Vec4& value)
    {
        TextureDesc desc{};
        desc.width = desc.height = 1;
        desc.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        auto texture = device->CreateTexture(desc);
        if (!texture.IsValid()) throw std::runtime_error("Fog test texture allocation failed");
        textures.push_back(texture);
        auto upload = Buffer(value.data(), sizeof(value));
        auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->CopyBufferToTextureSubresource(upload, texture, 0, 0, 1, 1);
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopyDest, ResourceState::ShaderResource));
        Submit(cl.get());
        return texture;
    }

    TextureHandle DepthTexture(uint32_t layers, float depthValue)
    {
        TextureDesc desc{};
        desc.width = desc.height = kSize;
        desc.arrayLayers = layers;
        desc.format = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
        desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::DepthStencil);
        auto texture = device->CreateTexture(desc);
        if (!texture.IsValid()) throw std::runtime_error("Fog test shadow allocation failed");
        textures.push_back(texture);
        auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        for (uint32_t layer = 0; layer < layers; ++layer)
        {
            RenderPassDesc pass{};
            pass.depthTarget = texture;
            pass.clearDepth = true;
            pass.clearDepthValue = depthValue;
            pass.useDepthView = true;
            pass.depthViewDesc.aspect = TextureAspect::Depth;
            pass.depthViewDesc.baseLayer = layer;
            pass.depthViewDesc.layerCount = 1;
            pass.depthViewDesc.levelCount = 1;
            cl->BeginRenderPass(pass);
            cl->EndRenderPass();
        }
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::DepthWrite, ResourceState::ShaderResource));
        Submit(cl.get());
        return texture;
    }

    struct Inputs
    {
        TextureHandle current{}, history{}, emission{}, spotMap{}, pointMap{}, sunMap{}, densityNoise{}, cloudShadowMap{};
        BufferHandle volumes{}, lights{}, spotData{}, pointData{}, lightIndices{}, lightClusters{}, sunData{};
        size_t lightBytes = sizeof(Lights);
        size_t pointBytes = sizeof(PointSlot);
    };
    struct Outputs { TextureHandle color, emission; };

    Outputs Dispatch(const char* shader, const Inputs& inputs)
    {
        std::vector<uint8_t> spv = ProductionShader(shader);
        DescriptorSetLayoutDesc layout{};
        for (uint32_t binding = 0; binding <= 21; ++binding)
        {
            auto type = DescriptorType::CombinedImageSampler;
            if (binding == 0 || binding == 15) type = DescriptorType::StorageImage;
            if (binding == 2 || binding == 4 || binding == 9 || binding == 10 || binding == 17)
                type = DescriptorType::UniformBuffer;
            if (binding == 6 || binding == 7 || binding == 8 || binding == 12 || binding == 19)
                type = DescriptorType::StorageBuffer;
            layout.bindings.push_back({binding, type, 1, kShaderStageCompute});
        }
        ComputePipelineDesc pipelineDesc{};
        pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(spv));
        pipelineDesc.DescriptorSetLayouts.push_back(device->InternDescriptorSetLayout(layout));
        auto pipeline = device->GetOrCreateComputePipeline(device->InternComputePipeline(pipelineDesc));
        if (!pipeline.IsValid()) throw std::runtime_error(std::string("Fog test pipeline creation failed: ") + shader);
        DescriptorSetDesc setDesc{};
        setDesc.layout = layout;
        auto set = device->CreateDescriptorSet(setDesc);
        sets.push_back(set);
        Outputs out{NewVolume(TextureFormat::R16G16B16A16_FLOAT), NewVolume(TextureFormat::R16G16B16A16_FLOAT)};
        device->UpdateStorageImageBinding(set, 0, out.color);
        device->UpdateStorageImageBinding(set, 15, out.emission);
        auto sampled = [&](uint32_t binding, TextureHandle texture, TextureHandle fallback, SamplerHandle sampler) {
            device->UpdateCombinedImageSamplerBinding(set, binding, texture.IsValid() ? texture : fallback, sampler);
        };
        sampled(1, inputs.current, neutral, linear);
        sampled(3, inputs.history, neutral, linear);
        sampled(5, inputs.sunMap, litPoint, compare);
        sampled(11, {}, neutral, linear);
        sampled(13, inputs.densityNoise, neutral, linear);
        sampled(14, {}, cube, linear);
        sampled(16, inputs.emission, neutral, linear);
        sampled(18, inputs.spotMap, litSpot, compare);
        sampled(20, inputs.pointMap, litPoint, compare);
        sampled(21, inputs.cloudShadowMap, white, linear);
        device->UpdateBufferBinding(set, 2, Buffer(params.data(), sizeof(params)), 0, sizeof(params));
        device->UpdateBufferBinding(set, 4, inputs.sunData.IsValid() ? inputs.sunData : zero, 0,
                                    inputs.sunData.IsValid() ? kShadowDataVec4s * sizeof(Vec4) : 1024);
        for (uint32_t binding : {9u, 10u})
            device->UpdateBufferBinding(set, binding, zero, 0, 1024);
        device->UpdateBufferBinding(set, 17, inputs.spotData.IsValid() ? inputs.spotData : zero, 0, sizeof(SpotShadow));
        device->UpdateStorageBufferBinding(set, 6, inputs.lightIndices.IsValid() ? inputs.lightIndices : zero, 0,
                                           inputs.lightIndices.IsValid() ? 0 : 1024);
        device->UpdateStorageBufferBinding(set, 7, inputs.lightClusters.IsValid() ? inputs.lightClusters : zero, 0,
                                           inputs.lightClusters.IsValid() ? 0 : 1024);
        device->UpdateStorageBufferBinding(set, 8, inputs.lights.IsValid() ? inputs.lights : zero, 0,
                                           inputs.lights.IsValid() ? inputs.lightBytes : 1024);
        device->UpdateStorageBufferBinding(set, 12, inputs.volumes.IsValid() ? inputs.volumes : zero, 0,
                                           inputs.volumes.IsValid() ? sizeof(Volumes) : 1024);
        device->UpdateStorageBufferBinding(set, 19, inputs.pointData.IsValid() ? inputs.pointData : zero, 0, inputs.pointBytes);
        auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        for (auto texture : {out.color, out.emission})
            cl->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::Undefined, ResourceState::UnorderedAccess));
        const bool cull = std::strcmp(shader, "cull") == 0;
        if (cull)
            for (auto buffer : {inputs.lightIndices, inputs.lightClusters})
                cl->Barrier(ResourceBarrier::CreateBufferBarrier(buffer, ResourceState::Undefined, ResourceState::UnorderedAccess));
        cl->SetPipeline(pipeline);
        cl->BindDescriptorSet(0, set, pipeline);
        const bool integrate = std::strcmp(shader, "integrate") == 0;
        cl->Dispatch((width + 7) / 8, (height + 7) / 8, integrate ? 1u : (depth + 7) / 8);
        if (cull)
            for (auto buffer : {inputs.lightIndices, inputs.lightClusters})
                cl->Barrier(ResourceBarrier::CreateBufferBarrier(buffer, ResourceState::UnorderedAccess, ResourceState::ShaderResource));
        for (auto texture : {out.color, out.emission})
            cl->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::UnorderedAccess, ResourceState::ShaderResource));
        Submit(cl.get());
        return out;
    }

    std::vector<Vec4> Read(TextureHandle texture)
    {
        BufferDesc desc{};
        desc.size = static_cast<size_t>(width) * height * depth * 8;
        desc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
        desc.memoryUsage = BufferMemoryUsage::Readback;
        auto buffer = device->CreateBuffer(desc);
        buffers.push_back(buffer);
        auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::ShaderResource, ResourceState::CopySource));
        cl->CopyTextureSubresourceToBuffer(texture, 0, 0, buffer, width, height, 0, 0, 0,
                                          width * 8, depth, width * height * 8);
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::CopySource, ResourceState::ShaderResource));
        Submit(cl.get());
        const auto* mapped = static_cast<const uint16_t*>(device->MapBuffer(buffer));
        if (!mapped) throw std::runtime_error("Fog test readback failed");
        std::vector<Vec4> result(static_cast<size_t>(width) * height * depth);
        for (size_t i = 0; i < result.size(); ++i)
            for (size_t c = 0; c < 4; ++c)
                result[i][c] = DecodeHalf(mapped[4 * i + c]);
        device->UnmapBuffer(buffer);
        return result;
    }

    void SetLights(Inputs& inputs, const std::vector<PackedLight>& lights)
    {
        std::vector<uint8_t> bytes(16 + lights.size() * sizeof(PackedLight));
        const uint32_t count = static_cast<uint32_t>(lights.size());
        std::memcpy(bytes.data(), &count, sizeof(count));
        std::memcpy(bytes.data() + 16, lights.data(), lights.size() * sizeof(PackedLight));
        inputs.lights = Buffer(bytes.data(), bytes.size());
        inputs.lightBytes = bytes.size();
    }

    uint32_t Cull(Inputs& inputs)
    {
        const uint32_t count = ((width + 7) / 8) * ((height + 7) / 8) * ((depth + 7) / 8);
        std::vector<uint32_t> indices(count * 64);
        std::vector<uint32_t> clusters(4 + count * 2);
        inputs.lightIndices = Buffer(indices.data(), indices.size() * sizeof(uint32_t));
        inputs.lightClusters = Buffer(clusters.data(), clusters.size() * sizeof(uint32_t));
        Dispatch("cull", inputs);
        const auto* mapped = static_cast<const uint32_t*>(device->MapBuffer(inputs.lightClusters));
        if (!mapped) throw std::runtime_error("Fog cluster readback failed");
        const uint32_t hits = mapped[5];
        device->UnmapBuffer(inputs.lightClusters);
        return hits;
    }

    Lights LocalLight(uint32_t type)
    {
        Lights lights{};
        auto& light = lights.lights[1]; // index zero intentionally disabled
        light.meta[0] = type;
        light.meta[1] = light.meta[3] = 1;
        light.posRange = {0, 0, 1, 10};
        light.dirIntensity = {0, 0, -1, 4};
        light.colorAreaWidth = {0, 1, 0, 0};
        light.areaParams[3] = 0.8f;
        light.spotParams = {0.5f, 1, 0, 0};
        light.shadowSlots[0] = 1;
        return lights;
    }

    // The red channel the lighting pass writes at the center froxel, with the cube's up `up` and the fog's
    // base height `baseHeight` (heightParams.x, with a falloff of 1).
    float LitCenter(const Inputs& inputs, const Vec4& up, float baseHeight)
    {
        params[29] = up;
        params[14] = {baseHeight, 1, 0, 1};
        const size_t center = kSize / 2 + kSize / 2 * kSize + kSize / 2 * kSize * kSize;
        return Read(Dispatch("light", inputs).color)[center][0];
    }

    uint32_t width = kSize, height = kSize, depth = kSize;
    std::unique_ptr<IDevice> device;
    std::vector<TextureHandle> textures;
    std::vector<BufferHandle> buffers;
    std::vector<DescriptorSetHandle> sets;
    SamplerHandle linear{}, compare{};
    TextureHandle neutral{}, white{}, litSpot{}, litPoint{}, cube{};
    BufferHandle zero{};
    std::array<Vec4, 30> params{};
};

TEST_F(VolumetricFogGpu, ClearingFogDoesNotRetainHistoryOpacity)
{
    Inputs inputs{};
    inputs.current = VolumeTexture(std::vector<Vec4>(kVoxelCount, {0.0f, 0.0f, 0.0f, 0.0f}));
    inputs.history = VolumeTexture(std::vector<Vec4>(kVoxelCount, {0.2f, 0.2f, 0.2f, 0.5f}));
    for (auto pixel : Read(Dispatch("temporal", inputs).color))
    {
        EXPECT_EQ(pixel[3], 0.0f);
        // Scale-aware empty-air clamping and the zero-extinction fallback keep radiance at zero.
        EXPECT_EQ(pixel[0], 0.0f);
        EXPECT_EQ(pixel[1], 0.0f);
        EXPECT_EQ(pixel[2], 0.0f);
    }
}

TEST_F(VolumetricFogGpu, TemporalPreservesExtinctionAboveOneWithoutTransmittanceClamp)
{
    Inputs inputs{};
    inputs.current = VolumeTexture(std::vector<Vec4>(kVoxelCount, {0.5f, 0.5f, 0.5f, 2.0f}));
    inputs.history = VolumeTexture(std::vector<Vec4>(kVoxelCount, {0.52f, 0.52f, 0.52f, 2.08f}));
    for (auto pixel : Read(Dispatch("temporal", inputs).color))
    {
        // Both channels must blend toward history within the scale-aware clamp band,
        // ruling out [0, 1] transmittance clamping, fixed 0.01 alpha padding, and pass-through.
        EXPECT_GT(pixel[0], 0.505f);
        EXPECT_LT(pixel[0], 0.52f);
        EXPECT_GT(pixel[3], 2.02f);
        EXPECT_LT(pixel[3], 2.10f);
    }
}

// Reprojecting local (radiance, extinction) before ray integration lets a moving
// perspective camera integrate along its current ray length and match analytical
// Beer-Lambert exp(-sigma_t * L), including dense media (sigma_t > 1) and empty air
// past the previous frame's grid range.
TEST_F(VolumetricFogGpu, TemporalBeforeIntegratePreservesBeerLambertUnderCameraMotion)
{
    width = 9;
    height = 9;
    depth = 16;
    constexpr float kMaxDistance = 8.0f;
    constexpr float kPrevCamZ = 0.0f;
    constexpr float kCurrCamZ = 2.0f;
    constexpr float kSlabEndZ = 8.0f;
    constexpr float kRadiance = 0.6f;
    constexpr float kScale = 4.0f;
    constexpr float kNear = 0.1f;
    constexpr float kFar = 100.0f;
    constexpr float kA = -kNear / (kFar - kNear);
    constexpr float kB = (kFar * kNear) / (kFar - kNear);

    // LH +Z forward reverse-Z perspective: current camera at z = 2, previous at z = 0.
    params[0] = {1.0f / kScale, 0.0f, 0.0f, 0.0f};
    params[1] = {0.0f, 1.0f / kScale, 0.0f, 0.0f};
    params[2] = {0.0f, 0.0f, kCurrCamZ / kB, 1.0f / kB};
    params[3] = {0.0f, 0.0f, 1.0f - kA * kCurrCamZ / kB, -kA / kB};
    params[8] = {0.0f, 0.0f, kCurrCamZ, 1.0f};
    params[18][2] = 0.0f; // perspective
    params[19] = {kMaxDistance, 1.0f, 0.92f, 0.0f};
    params[20] = {float(width), float(height), float(depth), 1.0f / float(depth)};
    params[21] = {0.0f, 1.0f, float(width), float(height)};
    params[23] = {kScale, 0.0f, 0.0f, 0.0f};
    params[24] = {0.0f, kScale, 0.0f, 0.0f};
    params[25] = {0.0f, 0.0f, kA, 1.0f};
    params[26] = {0.0f, 0.0f, kB - kA * kPrevCamZ, -kPrevCamZ};
    params[27] = {0.0f, 0.0f, kPrevCamZ, 1.0f};

    auto makeSlab = [&](float camZ, float sigmaT)
    {
        std::vector<Vec4> voxels(static_cast<size_t>(width) * height * depth);
        for (uint32_t z = 0; z < depth; ++z)
        {
            const float d = kMaxDistance * (float(z) + 0.5f) / float(depth);
            for (uint32_t y = 0; y < height; ++y)
            {
                const float ndcY = (1.0f - (float(y) + 0.5f) / float(height)) * 2.0f - 1.0f;
                for (uint32_t x = 0; x < width; ++x)
                {
                    const float ndcX = ((float(x) + 0.5f) / float(width)) * 2.0f - 1.0f;
                    const float rx = ndcX / kScale;
                    const float ry = ndcY / kScale;
                    const float invLen = 1.0f / std::sqrt(rx * rx + ry * ry + 1.0f);
                    const float worldZ = camZ + d * invLen;
                    const size_t idx = x + y * width + z * width * height;
                    voxels[idx] = worldZ <= kSlabEndZ ? Vec4{kRadiance, kRadiance, kRadiance, sigmaT}
                                                      : Vec4{0.0f, 0.0f, 0.0f, 0.0f};
                }
            }
        }
        return VolumeTexture(voxels);
    };

    for (const float sigmaT : {0.4f, 1.5f})
    {
        SCOPED_TRACE(sigmaT);
        Inputs temporalInputs{};
        temporalInputs.current = makeSlab(kCurrCamZ, sigmaT);
        temporalInputs.history = makeSlab(kPrevCamZ, sigmaT);
        const auto temporal = Dispatch("temporal", temporalInputs);
        const auto temporalVoxels = Read(temporal.color);

        Inputs integrateInputs{};
        integrateInputs.current = temporal.color;
        const auto integrated = Read(Dispatch("integrate", integrateInputs).color);

        constexpr uint32_t kCenterX = 4;
        constexpr uint32_t kCenterY = 4;
        constexpr float kSlabEndDistance = 5.75f; // z = 11: worldZ = 2.0 + 5.75 = 7.75 <= 8.0
        for (uint32_t z = 0; z < depth; ++z)
        {
            const float d = kMaxDistance * (float(z) + 0.5f) / float(depth);
            const float opticalLength = z <= 11u ? d : kSlabEndDistance;
            const float expectedT = std::exp(-sigmaT * opticalLength);
            const float expectedS = kRadiance * (1.0f - expectedT);
            const size_t idx = kCenterX + kCenterY * width + z * width * height;
            if (z >= 12u)
            {
                // prevDistance (8.25..9.75) exceeds kMaxDistance (8.0); out-of-frustum history must be rejected.
                EXPECT_EQ(temporalVoxels[idx][3], 0.0f) << "slice " << z;
                EXPECT_EQ(temporalVoxels[idx][0], 0.0f) << "slice " << z;
            }
            EXPECT_NEAR(integrated[idx][3], expectedT, 0.005f) << "slice " << z;
            EXPECT_NEAR(integrated[idx][0], expectedS, 0.005f) << "slice " << z;
        }
    }
}

// Blending source radiance J and extinction sigma separately manufactures excess
// in-scatter (J * sigma) when thin bright air meets dark dense fog. Premultiplying
// S = J * sigma before blending keeps the blended in-scatter within the input range.
TEST_F(VolumetricFogGpu, TemporalBlendDoesNotManufactureInScatterAtDensityEdge)
{
    constexpr Vec4 kThinBright{1.0f, 1.0f, 1.0f, 0.017f};
    constexpr Vec4 kDarkDense{0.017f, 0.017f, 0.017f, 1.0f};
    constexpr float kInputInScatter = kThinBright[0] * kThinBright[3];

    // Current frame: thin bright air (x < 4) meeting a dark dense fog wall (x >= 4).
    // History: the same fog wall one froxel closer (x >= 3), so at x = 3 history holds
    // dark dense fog inside the current 3x3+2 neighborhood clamp band with no motion.
    std::vector<Vec4> current(kVoxelCount, kThinBright);
    std::vector<Vec4> history(kVoxelCount, kThinBright);
    for (uint32_t z = 0; z < kSize; ++z)
    {
        for (uint32_t y = 0; y < kSize; ++y)
        {
            for (uint32_t x = 0; x < kSize; ++x)
            {
                const size_t idx = x + y * kSize + z * kSize * kSize;
                if (x >= 4u)
                    current[idx] = kDarkDense;
                if (x >= 3u)
                    history[idx] = kDarkDense;
            }
        }
    }

    Inputs inputs{};
    inputs.current = VolumeTexture(current);
    inputs.history = VolumeTexture(history);
    const auto out = Read(Dispatch("temporal", inputs).color);

    const size_t edgeIdx = 3u + 4u * kSize + 4u * kSize * kSize;
    const Vec4 pixel = out[edgeIdx];
    // Confirm history blended in (not pass-through) while density-change rejection bounds its step.
    EXPECT_GT(pixel[3], kThinBright[3] + 0.003f);
    EXPECT_LT(pixel[3], 0.035f);
    for (size_t c = 0; c < 3; ++c)
    {
        const float outInScatter = pixel[c] * pixel[3];
        EXPECT_LE(outInScatter, kInputInScatter + 5.0e-4f) << "channel " << c;
        EXPECT_GE(outInScatter, kInputInScatter - 5.0e-4f) << "channel " << c;
    }
}

// Under sub-froxel camera motion, hardware linear history sampling mixes radiance
// and extinction separately across a density edge and manufactures in-scatter.
// Premultiplied trilinear fetching keeps S = J * sigma bounded at the dense edge and at the empty-air edge.
TEST_F(VolumetricFogGpu, TemporalReprojectionUnderSubFroxelMotionDoesNotManufactureInScatter)
{
    constexpr Vec4 kThinBright{1.0f, 1.0f, 1.0f, 0.017f};
    constexpr Vec4 kDarkDense{0.017f, 0.017f, 0.017f, 1.0f};
    constexpr float kInputInScatter = kThinBright[0] * kThinBright[3];

    // Shift previous view-projection by half a froxel along x (-1/8 in NDC).
    params[26] = {-0.125f, 0.0f, 0.0f, 1.0f};

    std::vector<Vec4> current(kVoxelCount, kThinBright);
    std::vector<Vec4> history(kVoxelCount, kThinBright);
    for (uint32_t z = 0; z < kSize; ++z)
    {
        for (uint32_t y = 0; y < kSize; ++y)
        {
            for (uint32_t x = 0; x < kSize; ++x)
            {
                const size_t idx = x + y * kSize + z * kSize * kSize;
                if (x >= 4u)
                    current[idx] = kDarkDense;
                if (x >= 3u)
                    history[idx] = kDarkDense;
            }
        }
    }

    Inputs inputs{};
    inputs.current = VolumeTexture(current);
    inputs.history = VolumeTexture(history);
    const auto out = Read(Dispatch("temporal", inputs).color);
    for (size_t i = 0; i < out.size(); ++i)
        for (size_t c = 0; c < 4; ++c)
            ASSERT_TRUE(std::isfinite(out[i][c])) << "voxel " << i << " channel " << c;

    const size_t edgeIdx = 3u + 4u * kSize + 4u * kSize * kSize;
    const Vec4 pixel = out[edgeIdx];
    RecordProperty("edgeInScatter", std::to_string(pixel[0] * pixel[3]));
    EXPECT_GT(pixel[3], kThinBright[3] + 0.002f);
    EXPECT_LT(pixel[3], 0.035f);
    for (size_t c = 0; c < 3; ++c)
    {
        const float outInScatter = pixel[c] * pixel[3];
        EXPECT_LE(outInScatter, kInputInScatter + 5.0e-4f) << "channel " << c;
        EXPECT_GE(outInScatter, kInputInScatter - 5.0e-4f) << "channel " << c;
    }

    // Exercise empty-air history neighbors (zero-extinction fallback and half-empty edge).
    std::vector<Vec4> emptyCurrent(kVoxelCount, Vec4{0.0f, 0.0f, 0.0f, 0.0f});
    std::vector<Vec4> emptyHistory(kVoxelCount, Vec4{0.0f, 0.0f, 0.0f, 0.0f});
    for (uint32_t z = 0; z < kSize; ++z)
    {
        for (uint32_t y = 0; y < kSize; ++y)
        {
            for (uint32_t x = 0; x < kSize; ++x)
            {
                const size_t idx = x + y * kSize + z * kSize * kSize;
                if (x >= 3u)
                    emptyCurrent[idx] = kThinBright;
                if (x >= 4u)
                    emptyHistory[idx] = kThinBright;
            }
        }
    }

    inputs.current = VolumeTexture(emptyCurrent);
    inputs.history = VolumeTexture(emptyHistory);
    const auto emptyOut = Read(Dispatch("temporal", inputs).color);
    for (size_t i = 0; i < emptyOut.size(); ++i)
        for (size_t c = 0; c < 4; ++c)
            ASSERT_TRUE(std::isfinite(emptyOut[i][c])) << "voxel " << i << " channel " << c;

    const Vec4 emptyCell = emptyOut[2u + 4u * kSize + 4u * kSize * kSize];
    EXPECT_EQ(emptyCell[3], 0.0f);
    EXPECT_EQ(emptyCell[0], 0.0f);

    const Vec4 zeroHistoryCell = emptyOut[3u + 4u * kSize + 4u * kSize * kSize];
    EXPECT_GT(zeroHistoryCell[3], 0.0f);
    EXPECT_LE(zeroHistoryCell[0] * zeroHistoryCell[3], kInputInScatter + 5.0e-4f);
    EXPECT_NEAR(zeroHistoryCell[0], 1.0f, 0.02f);

    const Vec4 halfEmptyCell = emptyOut[4u + 4u * kSize + 4u * kSize * kSize];
    EXPECT_LE(halfEmptyCell[0] * halfEmptyCell[3], kInputInScatter + 5.0e-4f);
    EXPECT_NEAR(halfEmptyCell[0], 1.0f, 0.02f);
}

struct DepthEdgeGridDesc
{
    uint32_t Width{};
    uint32_t Height{};
    uint32_t Depth{};
    float MaxDistance{};
    float Scale{};
    float EdgeZ{};
    Vec4 NearValue{};
    Vec4 FarValue{};
};

std::vector<Vec4> BuildLinearPerspectiveDepthEdgeVoxels(const DepthEdgeGridDesc& grid, float camZ)
{
    std::vector<Vec4> voxels(static_cast<size_t>(grid.Width) * grid.Height * grid.Depth);
    for (uint32_t z = 0; z < grid.Depth; ++z)
    {
        const float d = grid.MaxDistance * (float(z) + 0.5f) / float(grid.Depth);
        for (uint32_t y = 0; y < grid.Height; ++y)
        {
            const float ndcY = (1.0f - (float(y) + 0.5f) / float(grid.Height)) * 2.0f - 1.0f;
            for (uint32_t x = 0; x < grid.Width; ++x)
            {
                const float ndcX = ((float(x) + 0.5f) / float(grid.Width)) * 2.0f - 1.0f;
                const float rx = ndcX / grid.Scale;
                const float ry = ndcY / grid.Scale;
                const float invLen = 1.0f / std::sqrt(rx * rx + ry * ry + 1.0f);
                const float worldZ = camZ + d * invLen;
                const size_t idx = x + y * grid.Width + z * grid.Width * grid.Height;
                voxels[idx] = (worldZ < grid.EdgeZ) ? grid.NearValue : grid.FarValue;
            }
        }
    }
    return voxels;
}

// Under a quarter-slice camera step along depth across a density edge, premultiplied
// trilinear history fetching must weight the nearer depth slice by (1 - frac.z) and the
// farther slice by frac.z while keeping in-scatter S = J * sigma bounded.
TEST_F(VolumetricFogGpu, TemporalReprojectionUnderSubSliceDepthMotionUsesCorrectDepthWeights)
{
    width = 9;
    height = 9;
    depth = 16;
    constexpr float kMaxDistance = 16.0f;
    constexpr float kPrevCamZ = 0.0f;
    constexpr float kCurrCamZ = 0.25f;
    constexpr float kEdgeZ = 4.25f;
    constexpr Vec4 kThinBright{1.0f, 1.0f, 1.0f, 0.017f};
    constexpr Vec4 kDarkDense{0.017f, 0.017f, 0.017f, 1.0f};
    constexpr float kInputInScatter = kThinBright[0] * kThinBright[3];
    constexpr float kScale = 4.0f;
    constexpr float kNear = 0.1f;
    constexpr float kFar = 100.0f;
    constexpr float kA = -kNear / (kFar - kNear);
    constexpr float kB = (kFar * kNear) / (kFar - kNear);

    // LH +Z forward reverse-Z perspective with linear 1 m slices: previous camera 0.25 m behind.
    params[0] = {1.0f / kScale, 0.0f, 0.0f, 0.0f};
    params[1] = {0.0f, 1.0f / kScale, 0.0f, 0.0f};
    params[2] = {0.0f, 0.0f, kCurrCamZ / kB, 1.0f / kB};
    params[3] = {0.0f, 0.0f, 1.0f - kA * kCurrCamZ / kB, -kA / kB};
    params[8] = {0.0f, 0.0f, kCurrCamZ, 1.0f};
    params[18][2] = 0.0f; // perspective
    params[19] = {kMaxDistance, 1.0f, 0.92f, 0.0f};
    params[20] = {float(width), float(height), float(depth), 1.0f / float(depth)};
    params[21] = {0.0f, 1.0f, float(width), float(height)};
    params[23] = {kScale, 0.0f, 0.0f, 0.0f};
    params[24] = {0.0f, kScale, 0.0f, 0.0f};
    params[25] = {0.0f, 0.0f, kA, 1.0f};
    params[26] = {0.0f, 0.0f, kB - kA * kPrevCamZ, -kPrevCamZ};
    params[27] = {0.0f, 0.0f, kPrevCamZ, 1.0f};

    const DepthEdgeGridDesc grid{width, height, depth, kMaxDistance, kScale, kEdgeZ, kThinBright, kDarkDense};
    Inputs inputs{};
    inputs.current = VolumeTexture(BuildLinearPerspectiveDepthEdgeVoxels(grid, kCurrCamZ));
    inputs.history = VolumeTexture(BuildLinearPerspectiveDepthEdgeVoxels(grid, kPrevCamZ));
    const auto out = Read(Dispatch("temporal", inputs).color);
    for (size_t i = 0; i < out.size(); ++i)
        for (size_t c = 0; c < 4; ++c)
            ASSERT_TRUE(std::isfinite(out[i][c])) << "voxel " << i << " channel " << c;

    // Slice 3 at center (worldZ = 3.75) reprojects to history slice coord 3.25 (frac.z = 0.25).
    // Correct weights (0.75, 0.25) give blended sigma ~ 0.02030; swapped weights give ~ 0.02690.
    constexpr uint32_t kCenterX = 4;
    constexpr uint32_t kCenterY = 4;
    constexpr uint32_t kEdgeSlice = 3;
    const size_t edgeIdx = kCenterX + kCenterY * width + kEdgeSlice * width * height;
    const Vec4 pixel = out[edgeIdx];
    RecordProperty("depthEdgeSigma", std::to_string(pixel[3]));
    RecordProperty("depthEdgeInScatter", std::to_string(pixel[0] * pixel[3]));
    constexpr float kExpectedSigma = 0.02030f;
    EXPECT_NEAR(pixel[3], kExpectedSigma, 0.001f);
    for (size_t c = 0; c < 3; ++c)
    {
        const float outInScatter = pixel[c] * pixel[3];
        EXPECT_LE(outInScatter, kInputInScatter + 5.0e-4f) << "channel " << c;
        EXPECT_GE(outInScatter, kInputInScatter - 5.0e-4f) << "channel " << c;
    }
}

// Under the default depth distribution 1.6, a camera step along the view axis moves a fixed fog
// layer to other slices. The history read must follow FogDistanceToSlice01(prevDistance).
TEST_F(VolumetricFogGpu, TemporalDepthReprojectionFollowsNonLinearDistributionUnderCameraMotion)
{
    width = 9;
    height = 9;
    depth = 16;
    constexpr float kMaxDistance = 16.0f;
    constexpr float kDepthDistribution = 1.6f;
    constexpr float kPrevCamZ = 0.0f;
    constexpr float kCurrCamZ = 4.0f;
    constexpr float kLayerMinZ = 6.5f;
    constexpr float kLayerMaxZ = 9.8f;
    constexpr Vec4 kCurrentLayer{0.50f, 0.50f, 0.50f, 2.00f};
    constexpr Vec4 kHistoryLayer{0.52f, 0.52f, 0.52f, 2.10f};
    constexpr float kScale = 4.0f;
    constexpr float kNear = 0.1f;
    constexpr float kFar = 100.0f;
    constexpr float kA = -kNear / (kFar - kNear);
    constexpr float kB = (kFar * kNear) / (kFar - kNear);

    params[0] = {1.0f / kScale, 0.0f, 0.0f, 0.0f};
    params[1] = {0.0f, 1.0f / kScale, 0.0f, 0.0f};
    params[2] = {0.0f, 0.0f, kCurrCamZ / kB, 1.0f / kB};
    params[3] = {0.0f, 0.0f, 1.0f - kA * kCurrCamZ / kB, -kA / kB};
    params[8] = {0.0f, 0.0f, kCurrCamZ, 1.0f};
    params[18][2] = 0.0f; // perspective
    params[19] = {kMaxDistance, kDepthDistribution, 0.92f, 0.0f};
    params[20] = {float(width), float(height), float(depth), 1.0f / float(depth)};
    params[21] = {0.0f, 1.0f, float(width), float(height)};
    params[23] = {kScale, 0.0f, 0.0f, 0.0f};
    params[24] = {0.0f, kScale, 0.0f, 0.0f};
    params[25] = {0.0f, 0.0f, kA, 1.0f};
    params[26] = {0.0f, 0.0f, kB - kA * kPrevCamZ, -kPrevCamZ};
    params[27] = {0.0f, 0.0f, kPrevCamZ, 1.0f};

    auto sliceDistance = [&](uint32_t z)
    {
        return kMaxDistance * std::pow((float(z) + 0.5f) / float(depth), kDepthDistribution);
    };
    auto makeLayer = [&](float camZ, const Vec4& layerValue)
    {
        std::vector<Vec4> voxels(static_cast<size_t>(width) * height * depth);
        for (uint32_t z = 0; z < depth; ++z)
        {
            const float d = sliceDistance(z);
            for (uint32_t y = 0; y < height; ++y)
            {
                const float ndcY = (1.0f - (float(y) + 0.5f) / float(height)) * 2.0f - 1.0f;
                for (uint32_t x = 0; x < width; ++x)
                {
                    const float ndcX = ((float(x) + 0.5f) / float(width)) * 2.0f - 1.0f;
                    const float rx = ndcX / kScale;
                    const float ry = ndcY / kScale;
                    const float invLen = 1.0f / std::sqrt(rx * rx + ry * ry + 1.0f);
                    const float worldZ = camZ + d * invLen;
                    const size_t idx = x + y * width + z * width * height;
                    voxels[idx] = (worldZ >= kLayerMinZ && worldZ <= kLayerMaxZ)
                                      ? layerValue
                                      : Vec4{0.0f, 0.0f, 0.0f, 0.0f};
                }
            }
        }
        return VolumeTexture(voxels);
    };

    Inputs inputs{};
    inputs.current = makeLayer(kCurrCamZ, kCurrentLayer);
    inputs.history = makeLayer(kPrevCamZ, kHistoryLayer);
    const auto temporalVoxels = Read(Dispatch("temporal", inputs).color);

    constexpr uint32_t kCenterX = 4;
    constexpr uint32_t kCenterY = 4;
    auto voxelAt = [&](uint32_t z) -> const Vec4&
    {
        return temporalVoxels[kCenterX + kCenterY * width + z * width * height];
    };

    // History (camera z 0) holds the layer on slices 9 to 11, the current grid (camera z 4) on 5
    // to 7. Slice 6 (z 7.79) reads the history at slice 9.70, inside the layer; coord.z (6.0) and
    // a linear inverse (7.29) read empty air.
    const Vec4 newCenter = voxelAt(6u);
    EXPECT_GT(newCenter[3], 2.012f);
    EXPECT_LT(newCenter[3], 2.10f);
    EXPECT_GT(newCenter[0], 0.502f);
    EXPECT_LT(newCenter[0], 0.515f);

    // Adjacent layer slices at the new world-distance position stay dense.
    EXPECT_GT(voxelAt(5u)[3], 1.90f);
    EXPECT_GT(voxelAt(7u)[3], 1.90f);

    // The old slice indices (9, 10, 11) where the layer sat in history must not ghost.
    for (uint32_t oldSlice : {9u, 10u, 11u})
    {
        EXPECT_EQ(voxelAt(oldSlice)[3], 0.0f) << "old slice " << oldSlice;
        EXPECT_EQ(voxelAt(oldSlice)[0], 0.0f) << "old slice " << oldSlice;
    }
}

TEST_F(VolumetricFogGpu, FilterPreservesDensityBoundaryAndSharpLightShaft)
{
    std::vector<Vec4> pixels(kVoxelCount);
    for (size_t i = 0; i < pixels.size(); ++i)
        pixels[i] = i % kSize < 4 ? Vec4{1, 0, 0, 0.2f} : Vec4{0, 0, 0, 0};
    Inputs inputs{};
    inputs.current = VolumeTexture(pixels);
    auto filtered = Read(Dispatch("filter", inputs).color);
    for (size_t i = 0; i < filtered.size(); ++i)
    {
        EXPECT_NEAR(filtered[i][3], pixels[i][3], 0.0002f);
        EXPECT_NEAR(filtered[i][0], pixels[i][0], 0.005f);
    }
    // A light boundary inside uniform fog must also remain sharp.
    for (auto& pixel : pixels) pixel[3] = 0.2f;
    inputs.current = VolumeTexture(pixels);
    filtered = Read(Dispatch("filter", inputs).color);
    EXPECT_GT(filtered[3][0], 0.98f);
    EXPECT_LT(filtered[4][0], 0.02f);
}

TEST_F(VolumetricFogGpu, FilterSmoothsSmallVariationsWithinUniformFog)
{
    std::vector<Vec4> pixels(kVoxelCount, {1, 1, 1, 0.2f});
    pixels[3] = {1.05f, 1.05f, 1.05f, 0.2f};
    Inputs inputs{};
    inputs.current = VolumeTexture(pixels);
    const auto filtered = Read(Dispatch("filter", inputs).color);
    EXPECT_GT(filtered[3][0], 1.0f);
    EXPECT_LT(filtered[3][0], 1.04f);
    EXPECT_NEAR(filtered[3][3], 0.2f, 0.0002f);
}

TEST_F(VolumetricFogGpu, LocalEmissionReachesLightingAndReplaceOverridesAdditive)
{
    // The renderer allocates the emission grid, and sets this flag, only when a
    // local volume can change emission — which is exactly the case under test.
    params[22][3] = 1;
    Volumes volumes{};
    volumes.volumes[0].emission = {0.5f, 0, 0, 0};
    volumes.volumes[1].emission = {0, 0.75f, 0, 0};
    Inputs inputs{};
    inputs.volumes = Buffer(&volumes, sizeof(volumes));
    const auto media = Dispatch("media", inputs);
    inputs.current = media.color;
    inputs.emission = media.emission;
    for (auto pixel : Read(Dispatch("light", inputs).color))
    {
        EXPECT_NEAR(pixel[0], 0.5f, 0.001f);
        EXPECT_NEAR(pixel[1], 0.75f, 0.001f);
        EXPECT_NEAR(pixel[2], 0.0f, 0.001f);
        EXPECT_GT(pixel[3], 0.29f);
    }
    volumes.volumes[1].params[3] = 2; // replace
    inputs.volumes = Buffer(&volumes, sizeof(volumes));
    const auto replacement = Dispatch("media", inputs);
    inputs.current = replacement.color;
    inputs.emission = replacement.emission;
    for (auto pixel : Read(Dispatch("light", inputs).color))
    {
        EXPECT_NEAR(pixel[0], 0.0f, 0.001f);
        EXPECT_NEAR(pixel[1], 0.75f, 0.001f);
    }

    // With no volume able to change emission the renderer leaves the grid at one
    // texel and clears the flag, and the lighting pass must fall back to the
    // view's own emission — the value every texel of that grid would have held.
    params[22][3] = 0;
    params[13] = {0.25f, 0.125f, 0, 0};
    for (auto pixel : Read(Dispatch("light", inputs).color))
    {
        EXPECT_NEAR(pixel[0], 0.25f, 0.001f);
        EXPECT_NEAR(pixel[1], 0.125f, 0.001f);
    }
    params[13] = {0, 0, 0, 0};
}

TEST_F(VolumetricFogGpu, SecondSpotLightUsesItsShadowAndHonorsCasterFlag)
{
    Inputs inputs{};
    inputs.current = VolumeTexture(std::vector<Vec4>(kVoxelCount, {1, 1, 1, 0.2f}));
    auto lights = LocalLight(2);
    inputs.lights = Buffer(&lights, sizeof(lights));
    SpotShadow shadow{};
    Identity(shadow.vp);
    inputs.spotData = Buffer(&shadow, sizeof(shadow));
    const size_t center = 4 + 4 * kSize + 4 * kSize * kSize;
    const auto lit = Read(Dispatch("light", inputs).color);
    EXPECT_GT(lit[center][1], 0.01f);
    EXPECT_NEAR(lit[center][0], 0.0f, 0.0001f);
    inputs.spotMap = DepthTexture(1, 1);
    EXPECT_NEAR(Read(Dispatch("light", inputs).color)[center][1], 0.0f, 0.0001f);
    lights.lights[1].meta[1] = 0;
    inputs.lights = Buffer(&lights, sizeof(lights));
    EXPECT_NEAR(Read(Dispatch("light", inputs).color)[center][1], lit[center][1], 0.001f);
}

TEST_F(VolumetricFogGpu, PointShadowUsesAssignedAtlasSlotAndRejectsMissingSlots)
{
    Inputs inputs{};
    inputs.current = VolumeTexture(std::vector<Vec4>(kVoxelCount, {1, 1, 1, 0.2f}));
    auto lights = LocalLight(1);
    inputs.lights = Buffer(&lights, sizeof(lights));
    std::array<PointSlot, 2> slots{};
    for (auto& matrix : slots[1].vp) Identity(matrix);
    slots[1].params = {1, 6, 0, 0};
    slots[1].extra = {4, 0.01f, 10, 0.5f};
    inputs.pointData = Buffer(slots.data(), sizeof(slots));
    inputs.pointBytes = sizeof(slots);
    const size_t center = 4 + 4 * kSize + 4 * kSize * kSize;
    const float lit = Read(Dispatch("light", inputs).color)[center][1];
    EXPECT_GT(lit, 0.01f);
    inputs.pointMap = DepthTexture(12, 1);
    EXPECT_NEAR(Read(Dispatch("light", inputs).color)[center][1], 0.0f, 0.0001f);
    inputs.pointBytes = sizeof(PointSlot); // only disabled slot zero is bound
    EXPECT_NEAR(Read(Dispatch("light", inputs).color)[center][1], lit, 0.001f);
}

TEST(VolumetricFogShader, TheLightKernelReadsAPointShadowSlotInPlace)
{
    // A local copy of the slot makes the driver keep all six face matrices in registers.
    const Tests::LocalStructs slots = Tests::ReadLocalStructs(ProductionShader("light"), "FogPointShadowSlot");
    EXPECT_TRUE(slots.Declared) << "the light kernel has no point shadow slot";
    EXPECT_EQ(slots.Locals, 0u);
}

TEST_F(VolumetricFogGpu, FogListsCullDistantLightsWithoutThe64LightCutoff)
{
    Inputs inputs{};
    inputs.current = VolumeTexture(std::vector<Vec4>(kVoxelCount, {1, 1, 1, 0.2f}));
    std::vector<PackedLight> lights(128, LocalLight(1).lights[1]);
    for (auto& light : lights)
    {
        light.meta[1] = 0;
        light.posRange = {100, 100, 100, 1};
    }
    lights[100].posRange = {0, 0, 1, 10};
    SetLights(inputs, lights);
    const auto full = Read(Dispatch("light", inputs).color);
    ASSERT_EQ(Cull(inputs), 1u);
    const auto culled = Read(Dispatch("light", inputs).color);
    EXPECT_GT(full[292][1], 0.01f);
    for (size_t i = 0; i < full.size(); ++i)
        EXPECT_NEAR(culled[i][1], full[i][1], 0.001f);
}

TEST_F(VolumetricFogGpu, OverflowFallsBackWithoutDroppingContributions)
{
    Inputs inputs{};
    inputs.current = VolumeTexture(std::vector<Vec4>(kVoxelCount, {1, 1, 1, 0.2f}));
    std::vector<PackedLight> lights(65, LocalLight(1).lights[1]);
    for (auto& light : lights)
    {
        light.meta[1] = 0;
        light.colorAreaWidth = {1, 0, 0, 0};
    }
    lights.back().colorAreaWidth = {0, 1, 0, 0};
    SetLights(inputs, lights);
    const auto full = Read(Dispatch("light", inputs).color);
    ASSERT_EQ(Cull(inputs), 65u);
    const auto culled = Read(Dispatch("light", inputs).color);
    EXPECT_GT(full[292][1], 0.01f);
    for (size_t i = 0; i < full.size(); ++i)
        for (size_t c = 0; c < 3; ++c)
            EXPECT_EQ(culled[i][c], full[i][c]);
}

TEST_F(VolumetricFogGpu, ConservativeBoundsMatchFullScanForPerspectiveAndOrthographic)
{
    std::mt19937 rng(7129);
    std::uniform_real_distribution<float> position(-4.0f, 4.0f), range(0.2f, 1.5f);
    std::vector<PackedLight> lights;
    for (uint32_t i = 0; i < 128; ++i)
    {
        auto light = LocalLight(i % 3 == 0 ? 4u : (i % 3 == 1 ? 2u : 1u)).lights[1];
        light.meta[1] = 0;
        light.meta[2] = i % 4;
        light.posRange = {position(rng), position(rng), position(rng), range(rng)};
        light.colorAreaWidth = {0.5f, 0.2f, 0.1f, 3};
        light.areaParams[0] = light.areaParams[1] = 2;
        light.areaRight[0] = 1;
        lights.push_back(light);
    }
    for (float orthographic : {0.0f, 1.0f})
    {
        params[18][2] = orthographic;
        Inputs inputs{};
        inputs.current = VolumeTexture(std::vector<Vec4>(kVoxelCount, {1, 1, 1, 0.2f}));
        SetLights(inputs, lights);
        const auto full = Read(Dispatch("light", inputs).color);
        const uint32_t count = Cull(inputs);
        ASSERT_GT(count, 0u);
        ASSERT_LT(count, 64u) << "Exercise the culled path, not overflow fallback";
        const auto culled = Read(Dispatch("light", inputs).color);
        float energy = 0;
        for (size_t i = 0; i < full.size(); ++i)
        {
            energy += full[i][0];
            for (size_t c = 0; c < 3; ++c)
                EXPECT_NEAR(culled[i][c], full[i][c], std::max(0.001f, full[i][c] * 0.002f));
        }
        EXPECT_GT(energy, 0.01f);
    }
}
TEST_F(VolumetricFogGpu, PartialBricksAndJitteredDepthMatchFullScan)
{
    width = 17;
    height = depth = 9;
    params[20] = {float(width), float(height), float(depth), 0};
    params[19] = {12, 2, 0.92f, 1};
    params[21][0] = 31;
    std::vector<PackedLight> lights(80, LocalLight(1).lights[1]);
    for (size_t i = 0; i < lights.size(); ++i)
    {
        lights[i].meta[1] = 0;
        lights[i].posRange = i < 10 ? Vec4{float(i % 3) - 1, 0, -float(i), 2}
                                   : Vec4{100, 100, 100, 1};
    }
    for (float orthographic : {0.0f, 1.0f})
    {
        params[18][2] = orthographic;
        Inputs inputs{};
        inputs.current = VolumeTexture(std::vector<Vec4>(width * height * depth, {1, 1, 1, 0.2f}));
        SetLights(inputs, lights);
        const auto full = Read(Dispatch("light", inputs).color);
        Cull(inputs);
        const auto* header = static_cast<const uint32_t*>(device->MapBuffer(inputs.lightClusters));
        ASSERT_NE(header, nullptr);
        EXPECT_EQ(header[0], 3u);
        EXPECT_EQ(header[1], 2u);
        EXPECT_EQ(header[2], 2u);
        device->UnmapBuffer(inputs.lightClusters);
        const auto culled = Read(Dispatch("light", inputs).color);
        float energy = 0;
        for (size_t i = 0; i < full.size(); ++i)
        {
            energy += full[i][1];
            EXPECT_NEAR(culled[i][1], full[i][1], std::max(0.001f, full[i][1] * 0.002f));
        }
        EXPECT_GT(energy, 0.01f);
    }
}
} // namespace

TEST_F(VolumetricFogGpu, MovingSunShadowHasPartialCoverageWithinDepthCells)
{
    // A planar blocker cuts a depth cell into lit and shadowed portions. A
    // small camera translation must change its coverage, not toggle a whole
    // slice between dark and lit (the visible bands during camera movement).
    Inputs inputs{};
    inputs.current = VolumeTexture(std::vector<Vec4>(kVoxelCount, {1, 1, 1, 0.2f}));
    params[10] = {1, 1, 1, 0};
    const size_t center = 4 + 4 * kSize + 4 * kSize * kSize;
    const float fullyLit = Read(Dispatch("light", inputs).color)[center][0];
    ASSERT_GT(fullyLit, 0.01f);
    std::array<Vec4, kShadowDataVec4s> shadow{};
    for (size_t column = 0; column < 4; ++column)
        shadow[column][column] = 1;
    shadow[16] = {10, 10, 10, 10};
    shadow[17] = {0, 0, 1, 10};
    inputs.sunData = Buffer(shadow.data(), sizeof(shadow));
    inputs.sunMap = DepthTexture(12, 0.5f);
    for (float distribution : {1.0f, 1.6f, 2.0f})
    {
        params[19][1] = distribution;
        const float nearDistance = std::pow(4.0f / kSize, distribution);
        const float farDistance = std::pow(5.0f / kSize, distribution);
        for (int quarter = 0; quarter <= 4; ++quarter)
        {
            params[3][2] = nearDistance - 0.5f + float(quarter) * 0.25f * (farDistance - nearDistance);
            const float actual = Read(Dispatch("light", inputs).color)[center][0] / fullyLit;
            EXPECT_NEAR(actual, float(quarter) * 0.25f, 0.02f)
                << "distribution " << distribution << ", camera step " << quarter;
        }
    }
}

TEST_F(VolumetricFogGpu, ZeroSunSkipsItsTapsAndADimSunKeepsThem)
{
    // The sun loop is skipped only where skipping cannot change the result: an
    // exactly black sun. A threshold instead of an exact zero would silently
    // drop sun shadows from a dim sky, so a dim sun still reads the cascades.
    Inputs inputs{};
    inputs.current = VolumeTexture(std::vector<Vec4>(kVoxelCount, {1, 1, 1, 0.2f}));
    const size_t center = 4 + 4 * kSize + 4 * kSize * kSize;

    params[10] = {0, 0, 0, 0};
    EXPECT_EQ(Read(Dispatch("light", inputs).color)[center][0], 0.0f);

    constexpr float kDimSun = 1.0f / 1024.0f;
    params[10] = {kDimSun, kDimSun, kDimSun, 0};
    const float unshadowed = Read(Dispatch("light", inputs).color)[center][0];
    ASSERT_GT(unshadowed, 0.0f);

    std::array<Vec4, kShadowDataVec4s> shadow{};
    for (size_t column = 0; column < 4; ++column)
        shadow[column][column] = 1;
    shadow[16] = {10, 10, 10, 10};
    shadow[17] = {0, 0, 1, 10};
    inputs.sunData = Buffer(shadow.data(), sizeof(shadow));
    inputs.sunMap = DepthTexture(12, 0.5f);
    params[3][2] = 4.0f / kSize - 0.5f;
    EXPECT_NEAR(Read(Dispatch("light", inputs).color)[center][0], 0.0f, unshadowed * 0.02f);
    params[3][2] = 5.0f / kSize - 0.5f;
    EXPECT_NEAR(Read(Dispatch("light", inputs).color)[center][0], unshadowed, unshadowed * 0.02f);
}

TEST_F(VolumetricFogGpu, TheCloudsTakeTheirShareOfTheSunInTheFog)
{
    Inputs inputs{};
    inputs.current = VolumeTexture(std::vector<Vec4>(kVoxelCount, {1, 1, 1, 0.2f}));
    params[10] = {1, 1, 1, 0};
    const size_t center = 4 + 4 * kSize + 4 * kSize * kSize;
    const float open = Read(Dispatch("light", inputs).color)[center][0];
    ASSERT_GT(open, 0.0f);

    // A layer from 100 m to 200 m over the fog, the sun straight above, and a map 1 km wide that lets a quarter through.
    std::array<Vec4, kShadowDataVec4s> shadow{};
    shadow[35] = {0, 0, 100, 1.0f / 100.0f};
    shadow[36] = {0, 0, 1.0f / 1000.0f, 1};
    inputs.sunData = Buffer(shadow.data(), sizeof(shadow));
    inputs.cloudShadowMap = Pixel({0.25f, 0, 0, 0});
    EXPECT_NEAR(Read(Dispatch("light", inputs).color)[center][0], open * 0.25f, open * 0.01f);

    // At no strength the map is not read.
    shadow[36][3] = 0;
    inputs.sunData = Buffer(shadow.data(), sizeof(shadow));
    EXPECT_NEAR(Read(Dispatch("light", inputs).color)[center][0], open, open * 0.01f);
}

TEST_F(VolumetricFogGpu, MovingLocalShadowsHavePartialCoverageWithinDepthCells)
{
    Inputs inputs{};
    inputs.current = VolumeTexture(std::vector<Vec4>(kVoxelCount, {1, 1, 1, 0.2f}));
    SpotShadow spot{};
    Identity(spot.vp);
    inputs.spotData = Buffer(&spot, sizeof(spot));
    std::array<PointSlot, 2> slots{};
    for (auto& matrix : slots[1].vp) Identity(matrix);
    slots[1].params = {1, 6, 0, 0};
    slots[1].extra = {8, 0.01f, 10, 1};
    inputs.pointData = Buffer(slots.data(), sizeof(slots));
    inputs.pointBytes = sizeof(slots);
    inputs.spotMap = DepthTexture(1, 0.5f);
    inputs.pointMap = DepthTexture(12, 0.5f);
    const size_t center = 4 + 4 * kSize + 4 * kSize * kSize;
    for (uint32_t type : {1u, 2u})
    {
        for (int quarter = 0; quarter <= 4; ++quarter)
        {
            params[3][2] = float(quarter) / (4 * kSize);
            auto lights = LocalLight(type);
            lights.lights[1].meta[1] = 0;
            inputs.lights = Buffer(&lights, sizeof(lights));
            const float fullyLit = Read(Dispatch("light", inputs).color)[center][1];
            ASSERT_GT(fullyLit, 0.01f);
            lights.lights[1].meta[1] = 1;
            inputs.lights = Buffer(&lights, sizeof(lights));
            const float actual = Read(Dispatch("light", inputs).color)[center][1] / fullyLit;
            EXPECT_NEAR(actual, float(quarter) * 0.25f, 0.02f)
                << "light type " << type << ", camera step " << quarter;
        }
    }
}

// The density noise repeats every unit of noise space. A view one sector east of the origin reads the same points at
// its own relative positions, and the origin's phase moves its noise back onto the lattice: the media pass gives both
// views the same density.
TEST_F(VolumetricFogGpu, MediaNoiseIsTheSameAtOnePointFromTwoSectors)
{
    constexpr float kSectorSize = 1024.0f;
    constexpr float kNoiseScale = 7.3f;
    std::vector<Vec4> noise(kVoxelCount);
    for (size_t i = 0; i < noise.size(); ++i)
    {
        const float texels = float(i % kSize + (i / kSize) % kSize + i / (kSize * kSize));
        noise[i] = {0.1f + 0.8f * texels / (3.0f * (kSize - 1)), 0, 0, 0};
    }
    Inputs inputs{};
    inputs.densityNoise = VolumeTexture(noise);
    params[15] = {1, kNoiseScale, 1, 1};
    params[16] = {1, 1, 1, 0.3f}; // keeps the noise coordinates of the near view inside (0, 1)
    params[17] = {1, 0, 0, 0};
    const auto nearOrigin = Read(Dispatch("media", inputs).color);
    params[3] = {-kSectorSize, 0, 0, 1};
    const double cells = double(kSectorSize) / double(kNoiseScale);
    params[28] = {float(cells - std::floor(cells)), 0, 0, 0};
    const auto nextSector = Read(Dispatch("media", inputs).color);

    float lowest = nearOrigin[0][3], highest = nearOrigin[0][3], largestDifference = 0.0f;
    for (size_t i = 0; i < nearOrigin.size(); ++i)
    {
        lowest = std::min(lowest, nearOrigin[i][3]);
        highest = std::max(highest, nearOrigin[i][3]);
        largestDifference = std::max(largestDifference, std::abs(nearOrigin[i][3] - nextSector[i][3]));
    }
    ASSERT_GT(highest - lowest, 0.01f) << "the noise does not vary over the froxels: the instrument is void";
    RecordProperty("largestDensityDifference", std::to_string(largestDifference));
    EXPECT_LT(largestDifference, 1e-3f) << "the density noise moves with the view's sector";
}

// The irradiance cube is on world axes. The fog's indirect light reads its sky along the bake eye's up
// (uIblUp) and its ground along the opposite direction: +Y and -Y on a flat planet.
TEST_F(VolumetricFogGpu, IndirectLightReadsTheIrradianceCubeAlongTheBakeEyesUp)
{
    // Face f (+X, -X, +Y, -Y, +Z, -Z) holds (f + 1) / 8 in every channel.
    std::array<Vec4, 6 * 4> faces{};
    for (size_t texel = 0; texel < faces.size(); ++texel)
    {
        const float value = float(texel / 4 + 1) / 8.0f;
        faces[texel] = {value, value, value, 1};
    }
    auto upload = Buffer(faces.data(), sizeof(faces));
    auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    for (uint32_t layer = 0; layer < 6; ++layer)
        cl->CopyBufferToTextureSubresource(upload, cube, 0, layer, 2, 2, layer * 4 * sizeof(Vec4));
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(cube, ResourceState::CopyDest, ResourceState::ShaderResource));
    Submit(cl.get());

    Inputs inputs{};
    inputs.current = VolumeTexture(std::vector<Vec4>(kVoxelCount, {1, 1, 1, 0.2f}));
    params[11] = {1, 1, 1, 1};
    params[18][3] = 1; // the IBL cube is live
    constexpr float kBelow = -1.0e6f; // every froxel at the top of the fog: the sky's irradiance
    constexpr float kAbove = 1.0e6f;  // every froxel at the bottom: the ground's
    EXPECT_NEAR(LitCenter(inputs, {0, 1, 0, 0}, kBelow), 3.0f / 8.0f, 1e-3f) << "a flat planet's sky is the +Y face";
    EXPECT_NEAR(LitCenter(inputs, {0, 1, 0, 0}, kAbove), 4.0f / 8.0f, 1e-3f) << "a flat planet's ground is the -Y face";
    EXPECT_NEAR(LitCenter(inputs, {1, 0, 0, 0}, kBelow), 1.0f / 8.0f, 1e-3f) << "an up along +X reads the sky on +X";
    EXPECT_NEAR(LitCenter(inputs, {1, 0, 0, 0}, kAbove), 2.0f / 8.0f, 1e-3f) << "and the ground on -X";
    EXPECT_NEAR(LitCenter(inputs, {0, 0, -1, 0}, kBelow), 6.0f / 8.0f, 1e-3f) << "an up along -Z reads the sky on -Z";
}
