// Dispatch the shipped blend, upload and resolve kernels, not CPU copies of their equations.
#include <gtest/gtest.h>

#include "Components/Rendering/DDGIVolume.h"
#include "Mathematics/HalfFloat.h"
#include "Mathematics/Vector3Int.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/NamedPushConstantWriter.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/ViewParamsLayout.h"
#include "DDGIShippedKernel.h"
#include "RayQueryTestDevice.h"
#include "TestDeviceHelper.h"
#include "Engine/Rendering/DDGIProbeWindow.h"
#include "Engine/Rendering/DDGIAtlasUploadState.h"
#include "Engine/Rendering/DDGIProbeFeature.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

using namespace GameEngine::Rendering;

namespace
{
class DDGIBlendComputeTest : public ::testing::Test
{
  protected:
    using V4 = std::array<float, 4>;
    // The world-space xyz of a vec4 UBO field, the form DDGIAtlasUploadState compares.
    static GameEngine::Mathematics::Vector3 ToVector3(const V4& value) { return {value[0], value[1], value[2]}; }
    static constexpr uint32_t kRays = 64;
    static constexpr uint32_t kTexels = 64;
    struct Params
    {
        std::array<int32_t, 4> minCell{0, 0, 0, 0};
        V4 size{2, 2, 2, 0};
        std::array<int32_t, 4> count{2, 2, 2, 8};
        V4 policy{2, 0, 0.97f, 1};
        std::array<uint32_t, 4> dispatch{0, kRays, 1, 0};
        V4 timing{1000.0f / 60.0f, 4, 3, 0.2f};
        V4 depth{1, 6, 0, 0};
    } params;

    void SetUp() override
    {
        device = CreateVulkanDeviceFast();
        if (!device)
            GTEST_SKIP() << "No Vulkan device available";
        std::string error;
        ASSERT_TRUE(LoadDDGIShippedKernel(*device, "ddgi_blend", blend, error)) << error;
    }

    static uint32_t Binding(const DDGIShippedKernel& kernel, const char* name)
    {
        const uint32_t binding = kernel.Binding(name);
        EXPECT_NE(binding, DDGIShippedKernel::kMissingBinding) << "the kernel declares no " << name;
        return binding;
    }

    void TearDown() override
    {
        if (!device)
            return;
        device->WaitForIdle();
        for (auto buffer : buffers)
            device->DestroyBuffer(buffer);
        for (auto texture : textures)
            device->DestroyTexture(texture);
        if (sampler.IsValid())
            device->DestroySampler(sampler);
    }

    BufferHandle MakeBuffer(const void* data, size_t bytes, bool uniform = false)
    {
        BufferDesc desc{};
        desc.size = bytes;
        desc.usage = static_cast<uint32_t>(uniform ? BufferUsage::Uniform : BufferUsage::Storage);
        desc.memoryUsage = uniform ? BufferMemoryUsage::Upload : BufferMemoryUsage::Readback;
        desc.debugName = "DDGI.BlendRegression.Buffer";
        auto buffer = device->CreateBuffer(desc);
        buffers.push_back(buffer);
        if (buffer.IsValid())
        {
            auto* mapped = device->MapBuffer(buffer);
            if (mapped)
            {
                std::memcpy(mapped, data, bytes);
                device->UnmapBuffer(buffer);
            }
            else
                ADD_FAILURE() << "Could not map test buffer";
        }
        return buffer;
    }

    // Host-written input buffer flushed via UpdateBuffer so Vulkan non-coherent memory sees CPU writes.
    BufferHandle MakeUploadInputBuffer(const void* data, size_t bytes, bool uniform)
    {
        BufferDesc bufferDesc{};
        bufferDesc.size = bytes;
        bufferDesc.usage = static_cast<uint32_t>(
            (uniform ? BufferUsage::Uniform : BufferUsage::Storage) | BufferUsage::TransferDst);
        bufferDesc.memoryUsage = BufferMemoryUsage::Upload;
        bufferDesc.debugName = "DDGI.BlendRegression.InputBuffer";
        const BufferHandle buffer = device->CreateBuffer(bufferDesc);
        buffers.push_back(buffer);
        if (buffer.IsValid())
        {
            device->UpdateBuffer(buffer, 0u, bytes, data);
        }
        return buffer;
    }

    // GPU-written output buffer initialized via UpdateBuffer and read back after WaitForIdle.
    BufferHandle MakeReadbackOutputBuffer(const void* initialData, size_t bytes)
    {
        BufferDesc bufferDesc{};
        bufferDesc.size = bytes;
        bufferDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst);
        bufferDesc.memoryUsage = BufferMemoryUsage::Readback;
        bufferDesc.debugName = "DDGI.BlendRegression.OutputBuffer";
        const BufferHandle buffer = device->CreateBuffer(bufferDesc);
        buffers.push_back(buffer);
        if (buffer.IsValid())
        {
            device->UpdateBuffer(buffer, 0u, bytes, initialData);
        }
        return buffer;
    }

    void Run(V4 ray, V4 history = {0, 0, 0, 0}, float age = 0, bool reset = false)
    {
        // Eight allocated slots but only slot zero is visited. The other seven
        // are sentinels for dispatch-window bounds, not expected CPU copies.
        std::vector<V4> rays(8 * kRays, ray);
        std::vector<V4> irradiance(8 * kTexels, history);
        std::vector<V4> depth(8 * kTexels, V4{2, 4, 0, 0});
        std::vector<float> temporal(8 * kTexels, age);
        std::vector<V4> cells(8, V4{0, 0, 0, 0});
        if (reset)
            cells[0] = {-1.0e30f, -1.0e30f, -1.0e30f, 0};
        std::array<BufferHandle, 6> handles{
            MakeBuffer(&params, sizeof(params), true),
            MakeBuffer(rays.data(), rays.size() * sizeof(V4)),
            MakeBuffer(irradiance.data(), irradiance.size() * sizeof(V4)),
            MakeBuffer(depth.data(), depth.size() * sizeof(V4)),
            MakeBuffer(temporal.data(), temporal.size() * sizeof(float)),
            MakeBuffer(cells.data(), cells.size() * sizeof(V4))};
        for (auto handle : handles)
            ASSERT_TRUE(handle.IsValid());
        DescriptorSetDesc dsDesc{};
        dsDesc.layout = blend.Layout;
        auto ds = device->CreateDescriptorSet(dsDesc);
        device->UpdateBufferBinding(ds, Binding(blend, "DDGIParams"), handles[0], 0, sizeof(params));
        const std::array<size_t, 5> sizes{rays.size() * sizeof(V4), irradiance.size() * sizeof(V4),
            depth.size() * sizeof(V4), temporal.size() * sizeof(float), cells.size() * sizeof(V4)};
        const std::array<const char*, 5> names{"DDGIRayBufferRO", "DDGIIrradianceState", "DDGIDepthState",
                                               "DDGITemporalState", "DDGIProbeCell"};
        for (uint32_t i = 1; i < 6; ++i)
            device->UpdateStorageBufferBinding(ds, Binding(blend, names[i - 1]), handles[i], 0, sizes[i - 1]);
        auto commands = device->CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->SetPipeline(blend.Pipeline);
        commands->BindDescriptorSet(0, ds, blend.Pipeline);
        // Over-dispatch intentionally: the production bounds check must keep
        // unvisited slots untouched even though their allocations exist.
        commands->Dispatch(8, 1, 1);
        commands->End();
        device->ExecuteCommandLists({commands.get()});
        device->WaitForIdle();
        result.resize(irradiance.size());
        auto* mapped = device->MapBuffer(handles[2]);
        ASSERT_NE(mapped, nullptr);
        std::memcpy(result.data(), mapped, sizes[1]);
        device->UnmapBuffer(handles[2]);
        depthResult.resize(depth.size());
        mapped = device->MapBuffer(handles[3]);
        ASSERT_NE(mapped, nullptr);
        std::memcpy(depthResult.data(), mapped, sizes[2]);
        device->UnmapBuffer(handles[3]);
        for (size_t i = kTexels; i < result.size(); ++i)
            for (size_t channel = 0; channel < 4; ++channel)
                if (std::isfinite(history[channel]))
                {
                    EXPECT_FLOAT_EQ(result[i][channel], history[channel]);
                }
    }

    void ExpectFinite()
    {
        ASSERT_GE(result.size(), kTexels);
        for (size_t i = 0; i < kTexels; ++i)
            for (float value : result[i])
                EXPECT_TRUE(std::isfinite(value)) << "texel " << i;
    }

    void CheckWindowedUploads()
    {
        using namespace GameEngine::Engine::Renderer;
        DDGIShippedKernel upload;
        std::string error;
        ASSERT_TRUE(LoadDDGIShippedKernel(*device, "ddgi_upload", upload, error)) << error;
        std::array<TextureHandle, 4> atlases;
        for (auto& atlas : atlases)
        {
            TextureDesc td{};
            td.width = 16;
            td.height = 32;
            td.depth = td.mipLevels = td.arrayLayers = td.sampleCount = 1;
            td.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
            td.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::TransferSrc);
            atlas = device->CreateTexture(td);
            textures.push_back(atlas);
            ASSERT_TRUE(atlas.IsValid());
        }
        struct UploadParams
        {
            std::array<int32_t, 4> minCell{0, 0, 0, 0};
            std::array<int32_t, 4> count{2, 2, 2, 8};
            std::array<uint32_t, 4> dispatch{0, 8, 0, 0};
            V4 filter{0, 0.5f, 6, 0};
        } up;
        // The world placement DDGIAtlasUploadState compares; two-metre cells.
        V4 min{0, 0, 0, 0};
        V4 size{2, 2, 2, 0};
        std::vector<V4> state(8 * kTexels), depth(8 * kTexels);
        std::vector<V4> cells(8);
        for (uint32_t p = 0; p < 8; ++p)
            cells[p] = {float(p % 2), float((p / 2) % 2), float(p / 4), 0};
        DDGIAtlasUploadState uploadState;
        uint32_t cursor = 0;
        for (uint32_t tick = 0; tick < 18; ++tick)
        {
            const auto window = ComputeDDGIProbeWindow(cursor, 1 + (tick * 3) % 7, 8);
            cursor = window.NextCursor;
            for (uint32_t p = window.Base; p < window.Base + window.Count; ++p)
                for (uint32_t t = 0; t < kTexels; ++t)
                {
                    state[p * kTexels + t] = {float(p + 1), float(t + tick), float(tick), 100};
                    depth[p * kTexels + t] = {float(p + tick + 1), float(t + 1), 0, 0};
                }
            // Allocation, filter strength and smoothness edits, a scroll and a
            // resize each refresh the whole atlas; every other tick uploads
            // only its window.
            if (tick == 6) up.filter[0] = 1;
            if (tick == 9) up.filter[1] = 0.75f;
            if (tick == 12)  // scroll by one cell: stale cells must upload black
            {
                min[0] = 2;
                up.minCell[0] = 1;
            }
            if (tick == 15) size[1] = 3;
            const bool full = uploadState.NeedsFullUpload(ToVector3(min), ToVector3(size), up.filter[0], up.filter[1]);
            EXPECT_EQ(full, tick == 0 || tick == 6 || tick == 9 || tick == 12 || tick == 15) << "tick " << tick;
            const auto irradiance = MakeBuffer(state.data(), state.size() * sizeof(V4));
            const auto distances = MakeBuffer(depth.data(), depth.size() * sizeof(V4));
            const auto records = MakeBuffer(cells.data(), cells.size() * sizeof(V4));
            constexpr size_t kBytes = 16 * 32 * 8; // RGBA16F
            std::array<std::vector<uint8_t>, 4> captured;
            auto commands = device->CreateCommandList(IDevice::QueueType::Graphics);
            commands->Begin();
            for (uint32_t arm = 0; arm < 2; ++arm)
            {
                up.dispatch[0] = (full || arm == 1) ? 0 : window.Base;
                up.dispatch[1] = (full || arm == 1) ? 8 : window.Count;
                const auto uniform = MakeBuffer(&up, sizeof(up), true);
                DescriptorSetDesc setDesc{};
                setDesc.layout = upload.Layout;
                const auto set = device->CreateDescriptorSet(setDesc);
                device->UpdateBufferBinding(set, Binding(upload, "DDGIParams"), uniform, 0, sizeof(up));
                device->UpdateStorageBufferBinding(set, Binding(upload, "DDGIIrradianceStateRO"), irradiance, 0,
                                                   state.size() * sizeof(V4));
                device->UpdateStorageBufferBinding(set, Binding(upload, "DDGIDepthStateRO"), distances, 0,
                                                   depth.size() * sizeof(V4));
                device->UpdateStorageBufferBinding(set, Binding(upload, "DDGIProbeCellRO"), records, 0,
                                                   cells.size() * sizeof(V4));
                device->UpdateStorageImageBinding(set, Binding(upload, "uIrradianceAtlas"), atlases[arm * 2]);
                device->UpdateStorageImageBinding(set, Binding(upload, "uDepthAtlas"), atlases[arm * 2 + 1]);
                for (uint32_t a = arm * 2; a < arm * 2 + 2; ++a)
                    commands->Barrier(ResourceBarrier::CreateTextureBarrier(atlases[a],
                        tick == 0 ? ResourceState::Undefined : ResourceState::CopySource,
                        ResourceState::UnorderedAccess));
                commands->SetPipeline(upload.Pipeline);
                commands->BindDescriptorSet(0, set, upload.Pipeline);
                commands->Dispatch(up.dispatch[1], 1, 1);
            }
            std::array<BufferHandle, 4> readbacks;
            for (uint32_t a = 0; a < 4; ++a)
            {
                BufferDesc rd{};
                rd.size = kBytes;
                rd.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
                rd.memoryUsage = BufferMemoryUsage::Readback;
                readbacks[a] = device->CreateBuffer(rd);
                buffers.push_back(readbacks[a]);
                ASSERT_TRUE(readbacks[a].IsValid());
                commands->Barrier(ResourceBarrier::CreateTextureBarrier(atlases[a],
                    ResourceState::UnorderedAccess, ResourceState::CopySource));
                commands->CopyTextureToBuffer(atlases[a], readbacks[a], 16, 32);
            }
            commands->End();
            device->ExecuteCommandLists({commands.get()});
            device->WaitForIdle();
            for (uint32_t a = 0; a < 4; ++a)
            {
                const auto* mapped = device->MapBuffer(readbacks[a]);
                ASSERT_NE(mapped, nullptr);
                captured[a].resize(kBytes);
                std::memcpy(captured[a].data(), mapped, kBytes);
                device->UnmapBuffer(readbacks[a]);
            }
            EXPECT_EQ(captured[0], captured[2]) << "irradiance at tick " << tick;
            EXPECT_EQ(captured[1], captured[3]) << "depth at tick " << tick;
            uploadState.Commit(ToVector3(min), ToVector3(size), up.filter[0], up.filter[1]);
        }
    }

    // A toroidal test grid of three probes per axis at one-metre spacing. Three is
    // not a power of two, so a remainder taken as unsigned differs from the true
    // remainder for a negative operand.
    using Cell = GameEngine::Mathematics::Vector3Int;
    static constexpr int32_t kWrapResolution = 3;
    static constexpr uint32_t kWrapProbes = kWrapResolution * kWrapResolution * kWrapResolution;

    // One axis of the slot that the fine probe slot view writes as slot / resolution in half precision.
    static int32_t SlotAxis(uint16_t halfBits)
    {
        return int32_t(std::lround(GameEngine::Mathematics::HalfToFloat(halfBits) * float(kWrapResolution)));
    }

    // The non-negative remainder of `value` by `modulus` > 0; C++ % truncates toward zero.
    static int32_t Wrap(int32_t value, int32_t modulus) { return ((value % modulus) + modulus) % modulus; }

    // The slot that holds world cell `cell` of a grid whose storage wraps per axis.
    static Cell SlotOfCell(const Cell& cell)
    {
        return {Wrap(cell.x, kWrapResolution), Wrap(cell.y, kWrapResolution), Wrap(cell.z, kWrapResolution)};
    }

    // Blends every slot of the test grid with corner cell `minCell` from unstamped
    // records and returns the records the shipped kernel stamps.
    void StampCellRecords(const Cell& minCell, std::vector<V4>& cells)
    {
        Params grid = params;
        grid.minCell = {minCell.x, minCell.y, minCell.z, 0};
        grid.count = {kWrapResolution, kWrapResolution, kWrapResolution, int32_t(kWrapProbes)};
        grid.dispatch = {0, kRays, kWrapProbes, 0};
        std::vector<V4> rays(kWrapProbes * kRays, V4{1, 1, 1, 2});
        std::vector<V4> state(kWrapProbes * kTexels, V4{0, 0, 0, 0});
        std::vector<float> temporal(kWrapProbes * kTexels, 0.0f);
        cells.assign(kWrapProbes, V4{-1.0e30f, -1.0e30f, -1.0e30f, 0});
        const size_t stateBytes = state.size() * sizeof(V4);
        const std::array<BufferHandle, 5> handles{MakeBuffer(rays.data(), rays.size() * sizeof(V4)),
            MakeBuffer(state.data(), stateBytes), MakeBuffer(state.data(), stateBytes),
            MakeBuffer(temporal.data(), temporal.size() * sizeof(float)),
            MakeBuffer(cells.data(), cells.size() * sizeof(V4))};
        const std::array<size_t, 5> sizes{rays.size() * sizeof(V4), stateBytes, stateBytes,
            temporal.size() * sizeof(float), cells.size() * sizeof(V4)};
        const std::array<const char*, 5> names{"DDGIRayBufferRO", "DDGIIrradianceState", "DDGIDepthState",
                                               "DDGITemporalState", "DDGIProbeCell"};
        const BufferHandle uniform = MakeBuffer(&grid, sizeof(grid), true);
        ASSERT_TRUE(uniform.IsValid());
        DescriptorSetDesc setDesc{};
        setDesc.layout = blend.Layout;
        const auto set = device->CreateDescriptorSet(setDesc);
        device->UpdateBufferBinding(set, Binding(blend, "DDGIParams"), uniform, 0, sizeof(grid));
        for (size_t i = 0; i < handles.size(); ++i)
        {
            ASSERT_TRUE(handles[i].IsValid());
            device->UpdateStorageBufferBinding(set, Binding(blend, names[i]), handles[i], 0, sizes[i]);
        }
        auto commands = device->CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        commands->SetPipeline(blend.Pipeline);
        commands->BindDescriptorSet(0, set, blend.Pipeline);
        commands->Dispatch(kWrapProbes, 1, 1);
        commands->End();
        device->ExecuteCommandLists({commands.get()});
        device->WaitForIdle();
        const auto* mapped = static_cast<const V4*>(device->MapBuffer(handles[4]));
        ASSERT_NE(mapped, nullptr);
        cells.assign(mapped, mapped + kWrapProbes);
        device->UnmapBuffer(handles[4]);
    }

    TextureHandle MakeImage(uint32_t width, uint32_t height, TextureFormat format, ResourceState state,
                            CommandList& commands)
    {
        TextureDesc desc{};
        desc.width = width;
        desc.height = height;
        desc.depth = desc.mipLevels = desc.arrayLayers = desc.sampleCount = 1;
        desc.format = static_cast<uint32_t>(format);
        desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::UnorderedAccess |
                                           TextureUsage::TransferSrc | TextureUsage::TransferDst);
        const TextureHandle texture = device->CreateTexture(desc);
        textures.push_back(texture);
        commands.Barrier(ResourceBarrier::CreateTextureBarrier(texture, ResourceState::Undefined, state));
        return texture;
    }

    // How the resolve reports the slot of a grid coordinate: the fine probe slot view reads
    // GE_DDGIProbeIndex alone; the coarse irradiance gather reads an atlas whose tiles hold their slot.
    enum class SlotSource
    {
        FineProbeSlotView,
        CoarseIrradianceGather
    };

    // GE_DDGI_TILE: one probe's octahedral interior and its gutter, in texels.
    static constexpr uint32_t kAtlasTile = 8;

    // An irradiance atlas of the test grid in the kernels' layout. Every texel of a tile holds
    // slot / resolution per axis, the encoding of the fine probe slot view.
    TextureHandle MakeSlotAtlas(CommandList& commands)
    {
        constexpr uint32_t kWidth = kWrapResolution * kAtlasTile;
        constexpr uint32_t kHeight = kWrapResolution * kWrapResolution * kAtlasTile;
        const TextureHandle atlas = MakeImage(kWidth, kHeight, TextureFormat::R16G16B16A16_FLOAT,
                                              ResourceState::CopyDest, commands);
        std::vector<uint16_t> texels(size_t{kWidth} * kHeight * 4);
        for (uint32_t row = 0; row < kHeight; ++row)
            for (uint32_t column = 0; column < kWidth; ++column)
            {
                const uint32_t tileRow = row / kAtlasTile;
                const std::array<uint32_t, 3> slot{column / kAtlasTile, tileRow % kWrapResolution,
                                                   tileRow / kWrapResolution};
                uint16_t* texel = &texels[(size_t{row} * kWidth + column) * 4];
                for (size_t axis = 0; axis < 3; ++axis)
                    texel[axis] = GameEngine::Mathematics::FloatToHalf(float(slot[axis]) / float(kWrapResolution));
                texel[3] = GameEngine::Mathematics::FloatToHalf(1.0f);
            }
        BufferDesc uploadDesc{};
        uploadDesc.size = texels.size() * sizeof(uint16_t);
        uploadDesc.usage = static_cast<uint32_t>(BufferUsage::TransferSrc);
        uploadDesc.memoryUsage = BufferMemoryUsage::Upload;
        const BufferHandle upload = device->CreateBuffer(uploadDesc);
        buffers.push_back(upload);
        std::memcpy(device->MapBuffer(upload), texels.data(), uploadDesc.size);
        device->UnmapBuffer(upload);
        commands.CopyBufferToTextureSubresource(upload, atlas, 0, 0, kWidth, kHeight);
        commands.Barrier(ResourceBarrier::CreateTextureBarrier(atlas, ResourceState::CopyDest,
                                                               ResourceState::ShaderResource));
        return atlas;
    }

    // The storage slot that the shipped resolve reports through `source` at each pixel of a
    // 3x3 view of grid layer `layer`, corner cell `minCell`. Pixel (x, y) sees grid coordinate
    // (x, y, layer).
    void ResolveProbeSlots(const DDGIShippedKernel& resolve, SlotSource source, const Cell& minCell,
                           int32_t layer, std::vector<Cell>& slots)
    {
        constexpr uint32_t kPixels = kWrapResolution * kWrapResolution;
        auto commands = device->CreateCommandList(IDevice::QueueType::Graphics);
        commands->Begin();
        const TextureHandle depth = MakeImage(kWrapResolution, kWrapResolution, TextureFormat::R32_FLOAT,
                                              ResourceState::CopyDest, *commands);
        const TextureHandle placeholder = MakeImage(1, 1, TextureFormat::R16G16B16A16_FLOAT,
                                                    ResourceState::ShaderResource, *commands);
        const TextureHandle lobes = MakeImage(1, 1, TextureFormat::R16G16B16A16_FLOAT,
                                              ResourceState::UnorderedAccess, *commands);
        const TextureHandle irradiance = MakeImage(kWrapResolution, kWrapResolution, TextureFormat::R16G16B16A16_FLOAT,
                                                   ResourceState::UnorderedAccess, *commands);
        const bool gather = source == SlotSource::CoarseIrradianceGather;
        const TextureHandle slotAtlas = gather ? MakeSlotAtlas(*commands) : placeholder;
        for (TextureHandle texture : {depth, placeholder, lobes, irradiance, slotAtlas})
            ASSERT_TRUE(texture.IsValid());
        // Reverse-Z raw depth 0.25 * (layer + 1) maps to grid layer `layer` below.
        const std::vector<float> rawDepth(kPixels, 0.25f * float(layer + 1));
        BufferDesc uploadDesc{};
        uploadDesc.size = rawDepth.size() * sizeof(float);
        uploadDesc.usage = static_cast<uint32_t>(BufferUsage::TransferSrc);
        uploadDesc.memoryUsage = BufferMemoryUsage::Upload;
        const BufferHandle upload = device->CreateBuffer(uploadDesc);
        buffers.push_back(upload);
        std::memcpy(device->MapBuffer(upload), rawDepth.data(), uploadDesc.size);
        device->UnmapBuffer(upload);
        commands->CopyBufferToTextureSubresource(upload, depth, 0, 0, kWrapResolution, kWrapResolution);
        commands->Barrier(ResourceBarrier::CreateTextureBarrier(depth, ResourceState::CopyDest,
                                                                ResourceState::ShaderResource));

        // Identity projection. Pixel centres sit at NDC -2/3, 0 and 2/3 (y down
        // the image), and the column-major inverse view takes them to the
        // corner cell plus 0, 1 and 2 on each axis. The render origin is zero, so
        // origin-relative positions are world positions.
        ViewParamsUBO view{};
        for (int i = 0; i < 4; ++i)
            view.ge_invProj[i * 5] = view.ge_prevViewProjRel[i * 5] = 1.0f;
        view.ge_invViewRel[0] = 1.5f;
        view.ge_invViewRel[5] = -1.5f;
        view.ge_invViewRel[10] = 4.0f;
        view.ge_invViewRel[12] = float(minCell.x + 1);
        view.ge_invViewRel[13] = float(minCell.y + 1);
        view.ge_invViewRel[14] = float(minCell.z - 1);
        view.ge_invViewRel[15] = 1.0f;

        // DDGIVolumeData. Slot view: C0 selects the view and C1 is the test grid. Gather: C0 is
        // the test grid with no normal bias and no visibility or classify weight, and C1 is off.
        // Lobes stay off in both.
        struct VolumeData
        {
            V4 min{0, 0, 0, 0};
            V4 size{1, 1, 1, 0};
            std::array<int32_t, 4> count{1, 1, 1, 1};
            V4 params0{1, 1, 0, 0};
            V4 params1{0, 1, 0, 1};
            std::array<int32_t, 4> params2{0, 0, 0, 0};
            std::array<int32_t, 4> params3{0, 6, 0, 0};
            std::array<int32_t, 4> minCell{0, 0, 0, 0};
        } coarse, fine;
        VolumeData& grid = gather ? coarse : fine;
        grid.min = {float(minCell.x), float(minCell.y), float(minCell.z), 0};
        grid.minCell = {minCell.x, minCell.y, minCell.z, 0};
        grid.size = {2, 2, 2, 0};
        grid.count = {kWrapResolution, kWrapResolution, kWrapResolution, int32_t(kWrapProbes)};
        grid.params1[0] = 1;
        if (gather)
            grid.params0[1] = 0;
        else
            coarse.params3[0] = static_cast<int32_t>(GameEngine::Components::DDGIDebugView::FineProbeSlot);
        const std::vector<V4> probeState(kWrapProbes, V4{0, 0, 0, 1});

        const BufferHandle viewBuffer = MakeBuffer(&view, sizeof(view), true);
        const BufferHandle coarseBuffer = MakeBuffer(&coarse, sizeof(coarse), true);
        const BufferHandle fineBuffer = MakeBuffer(&fine, sizeof(fine), true);
        const BufferHandle stateBuffer = MakeBuffer(probeState.data(), probeState.size() * sizeof(V4));
        DescriptorSetDesc setDesc{};
        setDesc.layout = resolve.Layout;
        const auto set = device->CreateDescriptorSet(setDesc);
        device->UpdateBufferBinding(set, Binding(resolve, "ViewParams"), viewBuffer, 0, sizeof(view));
        device->UpdateBufferBinding(set, Binding(resolve, "DDGIVolume"), coarseBuffer, 0, sizeof(coarse));
        device->UpdateBufferBinding(set, Binding(resolve, "DDGIVolumeFine"), fineBuffer, 0, sizeof(fine));
        for (const char* name : {"DDGIProbeStateRO", "DDGIProbeStateFineRO"})
            device->UpdateStorageBufferBinding(set, Binding(resolve, name), stateBuffer, 0,
                                               probeState.size() * sizeof(V4));
        device->UpdateCombinedImageSamplerBinding(set, Binding(resolve, "uViewDepth"), depth, sampler);
        for (const char* name : {"uPrevNormal", "uPrevIrradiance", "ge_ddgiIrradianceAtlasFine", "ge_ddgiDepthAtlasFine",
                                 "ge_ddgiRoughAtlas", "ge_ddgiGlossyAtlas", "ge_ddgiRoughAtlasFine",
                                 "ge_ddgiGlossyAtlasFine"})
            device->UpdateCombinedImageSamplerBinding(set, Binding(resolve, name), placeholder, sampler);
        // The depth tile at uParams3.y = 6 has the irradiance tile's layout. At zero visibility
        // strength the gather reads the moments but gives them no weight.
        for (const char* name : {"ge_ddgiIrradianceAtlas", "ge_ddgiDepthAtlas"})
            device->UpdateCombinedImageSamplerBinding(set, Binding(resolve, name), slotAtlas, sampler);
        device->UpdateStorageImageBinding(set, Binding(resolve, "uResolveRough"), lobes);
        device->UpdateStorageImageBinding(set, Binding(resolve, "uResolveGlossy"), lobes);
        device->UpdateStorageImageBinding(set, Binding(resolve, "uResolveIrradiance"), irradiance);

        commands->SetPipeline(resolve.Pipeline);
        commands->BindDescriptorSet(0, set, resolve.Pipeline);
        NamedPushConstantWriter push(resolve.Meta, resolve.Meta.PushConstants[0].Name);
        push.Add("debugInvExposure", 1.0f);
        push.Add("prevNormalValid", 0u);
        push.Flush(commands.get());
        commands->Dispatch(1, 1, 1);
        const BufferHandle readback = device->CreateReadbackBuffer(kPixels * 4 * sizeof(uint16_t));
        buffers.push_back(readback);
        commands->Barrier(ResourceBarrier::CreateTextureBarrier(irradiance, ResourceState::UnorderedAccess,
                                                                ResourceState::CopySource));
        commands->CopyTextureSubresourceToBuffer(irradiance, 0, 0, readback, kWrapResolution, kWrapResolution);
        commands->End();
        device->ExecuteCommandLists({commands.get()});
        device->WaitForIdle();

        // Both sources write slot / resolution per axis.
        const auto* halves = static_cast<const uint16_t*>(device->MapBuffer(readback));
        ASSERT_NE(halves, nullptr);
        slots.clear();
        for (uint32_t pixel = 0; pixel < kPixels; ++pixel)
            slots.emplace_back(SlotAxis(halves[pixel * 4]), SlotAxis(halves[pixel * 4 + 1]),
                               SlotAxis(halves[pixel * 4 + 2]));
        device->UnmapBuffer(readback);
    }

    // At every coordinate of the test grid with corner cell (-2, -1, -2), the resolve reports
    // through `source` the slot that holds the cell there.
    void ExpectEveryCoordinateFindsItsSlotBelowTheOrigin(SlotSource source)
    {
        DDGIShippedKernel resolve;
        std::string error;
        ASSERT_TRUE(LoadDDGIShippedKernel(*device, "ddgi_glossy_resolve", resolve, error)) << error;
        sampler = device->CreateSampler(SamplerDesc::PointClamp("DDGI.BlendRegression.Sampler"));
        ASSERT_TRUE(sampler.IsValid());
        const Cell minCell{-2, -1, -2};
        for (int32_t layer = 0; layer < kWrapResolution; ++layer)
        {
            std::vector<Cell> slots;
            ResolveProbeSlots(resolve, source, minCell, layer, slots);
            ASSERT_EQ(slots.size(), size_t(kWrapResolution * kWrapResolution));
            for (int32_t y = 0; y < kWrapResolution; ++y)
                for (int32_t x = 0; x < kWrapResolution; ++x)
                {
                    const Cell& slot = slots[y * kWrapResolution + x];
                    const Cell expected = SlotOfCell(minCell + Cell{x, y, layer});
                    EXPECT_EQ(slot, expected) << "coordinate (" << x << ", " << y << ", " << layer
                                              << ") reports slot (" << slot.x << ", " << slot.y << ", " << slot.z
                                              << "), expected (" << expected.x << ", " << expected.y << ", "
                                              << expected.z << ")";
                }
        }
    }

    std::unique_ptr<IDevice> device;
    DDGIShippedKernel blend;
    std::vector<BufferHandle> buffers;
    std::vector<TextureHandle> textures;
    SamplerHandle sampler;
    std::vector<V4> result;
    std::vector<V4> depthResult;
};

TEST_F(DDGIBlendComputeTest, NonFiniteRaysDoNotPoisonIrradiance)
{
    for (float invalid : {std::numeric_limits<float>::quiet_NaN(),
                          std::numeric_limits<float>::infinity(),
                          -std::numeric_limits<float>::infinity()})
    {
        Run({invalid, 1, 2, 2});
        ExpectFinite();
        for (size_t i = 0; i < kTexels; ++i)
            EXPECT_FLOAT_EQ(result[i][0], 0.0f);
    }
}

TEST_F(DDGIBlendComputeTest, PoisonedHistoryRecoversOnNextFiniteVisit)
{
    const float nan = std::numeric_limits<float>::quiet_NaN();
    Run({1, 1, 1, 2}, {nan, nan, nan, nan}, nan);
    ExpectFinite();
    for (size_t i = 0; i < kTexels; ++i)
        EXPECT_NEAR(result[i][0], 1.0f, 0.04f);
}

// The blend kernel on a ray query device that asks for the validation layer.
// When the layer loads, a test fails on any validation error of its dispatches.
class DDGIBlendValidatedComputeTest : public DDGIBlendComputeTest
{
  protected:
    void SetUp() override
    {
        device = CreateRayQueryDevice(true);
        if (!device)
            GTEST_SKIP() << "No ray query device";
        std::string error;
        ASSERT_TRUE(LoadDDGIShippedKernel(*device, "ddgi_blend", blend, error)) << error;
        device->ResetValidationStats();
    }

    void TearDown() override
    {
        if (device && device->GetValidationStats().Enabled)
        {
            device->WaitForIdle();
            EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
        }
        DDGIBlendComputeTest::TearDown();
    }
};

// A finite negative channel is not valid light. Without the ray guard it passes
// the luma-only change tests and stays in the history, where it feeds the bounce.
TEST_F(DDGIBlendValidatedComputeTest, RaysWithANegativeChannelDoNotReachTheHistory)
{
    for (const V4& ray : {V4{-1, 1, 2, 2}, V4{1, -1, 2, 2}, V4{1, 1, -2, 2}})
    {
        Run(ray);
        ExpectFinite();
        for (size_t i = 0; i < kTexels; ++i)
            for (size_t channel = 0; channel < 3; ++channel)
                EXPECT_FLOAT_EQ(result[i][channel], 0.0f) << "texel " << i << " channel " << channel;
    }
}

// History with an infinite or a finite negative channel is clean after one
// update with valid rays, where 32 steady ticks would keep valid history.
TEST_F(DDGIBlendValidatedComputeTest, PoisonedHistoryIsCleanAfterOneUpdate)
{
    const float kInfinity = std::numeric_limits<float>::infinity();
    const std::pair<V4, float> kPoisons[] = {{{kInfinity, 1, 1, 1}, 32}, {{-5, 1, 10, 1}, 32}, {{1, 1, -0.5f, 1}, 32}};
    for (const auto& [history, age] : kPoisons)
    {
        Run({1, 1, 1, 2}, history, age);
        ExpectFinite();
        for (size_t i = 0; i < kTexels; ++i)
            for (size_t channel = 0; channel < 3; ++channel)
                EXPECT_NEAR(result[i][channel], 1.0f, 0.04f) << "texel " << i << " channel " << channel;
    }
}

TEST_F(DDGIBlendComputeTest, ConstantRadianceSeedsInIrradianceOverPiUnits)
{
    Run({1, 2, 3, 2});
    ExpectFinite();
    for (size_t i = 0; i < kTexels; ++i)
    {
        EXPECT_NEAR(result[i][0], 1.0f, 0.04f);
        EXPECT_NEAR(result[i][1], 2.0f, 0.08f);
        EXPECT_NEAR(result[i][2], 3.0f, 0.12f);
    }
}

TEST_F(DDGIBlendComputeTest, ChangedCellDiscardsHistoryWhileStableCellRetainsIt)
{
    Run({0, 0, 0, 2}, {1, 1, 1, 1}, 32);
    ExpectFinite();
    EXPECT_GT(result[0][0], 0.5f);
    EXPECT_LT(result[0][0], 1.0f);
    Run({0, 0, 0, 2}, {1, 1, 1, 1}, 32, true);
    ExpectFinite();
    for (size_t i = 0; i < kTexels; ++i)
        EXPECT_FLOAT_EQ(result[i][0], 0.0f);
}
TEST_F(DDGIBlendComputeTest, ReflectionMomentsKeepTheTrueDistanceWhileDiffuseMomentsStayBounded)
{
    // Two-metre probe spacing: the diffuse moments' local bound.
    const float bound = 1.5f * std::sqrt(12.0f);
    const float volumeDiagonal = std::sqrt(12.0f);
    constexpr float kFarWall = 20.0f;
    constexpr float kMiss = -1.0f;
    for (const auto& [rayDistance, reflectionDistance] :
         {std::pair{kFarWall, kFarWall}, std::pair{kMiss, volumeDiagonal}})
    {
        for (bool cellChanged : {true, false})
        {
            // Either way the texel takes the fresh estimate whole, so it holds this
            // tick's moments of rays that all travelled the same distance: a changed
            // cell discards its history, and the unchanged cell, whose irradiance
            // history is converged, has a depth history ({2, 4, 0, 0}) with a
            // bounded pair but no reflection pair, which is unseeded state and must
            // not be blended in.
            SCOPED_TRACE(cellChanged ? "changed cell" : "history without a reflection pair");
            Run({1, 1, 1, rayDistance}, {1, 1, 1, 1}, 32, cellChanged);
            ASSERT_GE(depthResult.size(), kTexels);
            for (size_t i = 0; i < kTexels; ++i)
            {
                EXPECT_NEAR(depthResult[i][0], bound, bound * 1.0e-4f) << "texel " << i;
                EXPECT_NEAR(depthResult[i][1], bound * bound, bound * bound * 1.0e-4f) << "texel " << i;
                EXPECT_NEAR(depthResult[i][2], reflectionDistance, reflectionDistance * 1.0e-4f) << "texel " << i;
                EXPECT_NEAR(depthResult[i][3], reflectionDistance * reflectionDistance,
                            reflectionDistance * reflectionDistance * 1.0e-4f)
                    << "texel " << i;
            }
        }
    }
}

TEST_F(DDGIBlendComputeTest, FineDepthBlendAndUploadCarryBothMomentPairs)
{
    DDGIShippedKernel depthBlend;
    DDGIShippedKernel depthUpload;
    std::string error;
    ASSERT_TRUE(LoadDDGIShippedKernel(*device, "ddgi_depth_blend", depthBlend, error)) << error;
    ASSERT_TRUE(LoadDDGIShippedKernel(*device, "ddgi_depth_upload", depthUpload, error)) << error;

    constexpr uint32_t kProbes = 8;
    constexpr uint32_t kFineTile = 16;  // GE_DDGI_DEPTH_TILE_FINE
    constexpr uint32_t kFineTexels = kFineTile * kFineTile;
    constexpr uint32_t kAtlasWidth = 2 * kFineTile;
    constexpr uint32_t kAtlasHeight = 2 * 2 * kFineTile;
    constexpr float kFarWall = 20.0f;
    const float bound = 1.5f * std::sqrt(12.0f);  // two-metre probe spacing

    // Every slot's cell record matches its cell, so nothing reads as scrolled.
    std::vector<V4> cells(kProbes);
    for (uint32_t p = 0; p < kProbes; ++p)
        cells[p] = {float(p % 2), float((p / 2) % 2), float(p / 4), 0};
    const auto records = MakeBuffer(cells.data(), cells.size() * sizeof(V4));

    // Blend: every ray hits a wall past the local bound. The bounded pair
    // stops at the bound and the true-distance pair keeps the wall.
    Params fine = params;
    fine.dispatch = {0, kRays, kProbes, 0};
    fine.depth = {1, 14, 0, 0};  // GE_DDGI_DEPTH_OCT_RES_FINE interior
    std::vector<V4> rays(kProbes * kRays, V4{1, 1, 1, kFarWall});
    std::vector<V4> state(kProbes * kFineTexels, V4{0, 0, 0, 0});
    const auto blendParams = MakeBuffer(&fine, sizeof(fine), true);
    const auto rayBuffer = MakeBuffer(rays.data(), rays.size() * sizeof(V4));
    const auto stateBuffer = MakeBuffer(state.data(), state.size() * sizeof(V4));
    DescriptorSetDesc blendSetDesc{};
    blendSetDesc.layout = depthBlend.Layout;
    const auto blendSet = device->CreateDescriptorSet(blendSetDesc);
    device->UpdateBufferBinding(blendSet, Binding(depthBlend, "DDGIParams"), blendParams, 0, sizeof(fine));
    device->UpdateStorageBufferBinding(blendSet, Binding(depthBlend, "DDGIRayBufferRO"), rayBuffer, 0,
                                       rays.size() * sizeof(V4));
    device->UpdateStorageBufferBinding(blendSet, Binding(depthBlend, "DDGIDepthState"), stateBuffer, 0,
                                       state.size() * sizeof(V4));
    device->UpdateStorageBufferBinding(blendSet, Binding(depthBlend, "DDGIProbeCellRO"), records, 0,
                                       cells.size() * sizeof(V4));
    auto commands = device->CreateCommandList(IDevice::QueueType::Graphics);
    commands->Begin();
    commands->SetPipeline(depthBlend.Pipeline);
    commands->BindDescriptorSet(0, blendSet, depthBlend.Pipeline);
    commands->Dispatch(kProbes, 1, 1);
    commands->End();
    device->ExecuteCommandLists({commands.get()});
    device->WaitForIdle();
    const auto* blended = static_cast<const V4*>(device->MapBuffer(stateBuffer));
    ASSERT_NE(blended, nullptr);
    for (uint32_t i = 0; i < kProbes * kFineTexels; ++i)
    {
        EXPECT_NEAR(blended[i][0], bound, bound * 1.0e-4f) << "texel " << i;
        EXPECT_NEAR(blended[i][1], bound * bound, bound * bound * 1.0e-4f) << "texel " << i;
        EXPECT_NEAR(blended[i][2], kFarWall, kFarWall * 1.0e-4f) << "texel " << i;
        EXPECT_NEAR(blended[i][3], kFarWall * kFarWall, kFarWall * kFarWall * 1.0e-4f) << "texel " << i;
    }
    device->UnmapBuffer(stateBuffer);

    // Upload: an authored state whose four channels are exact in half
    // precision, so the RGBA16F atlas is checked bit for bit.
    constexpr std::array<uint16_t, 4> kExpectedHalfBits{0x4000, 0x4400, 0x4D00, 0x5E40};  // 2, 4, 20, 400
    std::vector<V4> authored(kProbes * kFineTexels, V4{2, 4, 20, 400});
    const auto authoredBuffer = MakeBuffer(authored.data(), authored.size() * sizeof(V4));
    struct UploadParams
    {
        std::array<int32_t, 4> minCell{0, 0, 0, 0};
        std::array<int32_t, 4> count{2, 2, 2, 8};
        std::array<uint32_t, 4> dispatch{0, kProbes, 0, 0};
    } up;
    const auto uploadParams = MakeBuffer(&up, sizeof(up), true);
    TextureDesc td{};
    td.width = kAtlasWidth;
    td.height = kAtlasHeight;
    td.depth = td.mipLevels = td.arrayLayers = td.sampleCount = 1;
    td.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    td.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::TransferSrc);
    const auto atlas = device->CreateTexture(td);
    textures.push_back(atlas);
    ASSERT_TRUE(atlas.IsValid());
    DescriptorSetDesc uploadSetDesc{};
    uploadSetDesc.layout = depthUpload.Layout;
    const auto uploadSet = device->CreateDescriptorSet(uploadSetDesc);
    device->UpdateBufferBinding(uploadSet, Binding(depthUpload, "DDGIParams"), uploadParams, 0,
                                sizeof(up));
    device->UpdateStorageBufferBinding(uploadSet, Binding(depthUpload, "DDGIDepthStateRO"), authoredBuffer, 0,
                                       authored.size() * sizeof(V4));
    device->UpdateStorageBufferBinding(uploadSet, Binding(depthUpload, "DDGIProbeCellRO"), records, 0,
                                       cells.size() * sizeof(V4));
    device->UpdateStorageImageBinding(uploadSet, Binding(depthUpload, "uDepthAtlas"), atlas);
    constexpr size_t kAtlasBytes = size_t{kAtlasWidth} * kAtlasHeight * 4 * sizeof(uint16_t);
    BufferDesc rd{};
    rd.size = kAtlasBytes;
    rd.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
    rd.memoryUsage = BufferMemoryUsage::Readback;
    const auto readback = device->CreateBuffer(rd);
    buffers.push_back(readback);
    ASSERT_TRUE(readback.IsValid());
    commands = device->CreateCommandList(IDevice::QueueType::Graphics);
    commands->Begin();
    commands->Barrier(ResourceBarrier::CreateTextureBarrier(atlas, ResourceState::Undefined,
                                                            ResourceState::UnorderedAccess));
    commands->SetPipeline(depthUpload.Pipeline);
    commands->BindDescriptorSet(0, uploadSet, depthUpload.Pipeline);
    commands->Dispatch(kProbes, 1, 1);
    commands->Barrier(ResourceBarrier::CreateTextureBarrier(atlas, ResourceState::UnorderedAccess,
                                                            ResourceState::CopySource));
    commands->CopyTextureToBuffer(atlas, readback, kAtlasWidth, kAtlasHeight);
    commands->End();
    device->ExecuteCommandLists({commands.get()});
    device->WaitForIdle();
    const auto* texels = static_cast<const uint16_t*>(device->MapBuffer(readback));
    ASSERT_NE(texels, nullptr);
    for (uint32_t i = 0; i < kAtlasWidth * kAtlasHeight; ++i)
        for (uint32_t channel = 0; channel < 4; ++channel)
            EXPECT_EQ(texels[i * 4 + channel], kExpectedHalfBits[channel]) << "texel " << i << " channel " << channel;
    device->UnmapBuffer(readback);
}

TEST_F(DDGIBlendComputeTest, WindowedGpuUploadsMatchFullUploadsAcrossBudgetsFilterScrollAndResize)
{
    CheckWindowedUploads();
}

// GE_DDGIProbeCoord: slot minus corner cell is negative on an axis for some slot
// of every grid whose corner cell is not zero on that axis.
TEST_F(DDGIBlendComputeTest, CellRecordsHoldTheWrappedCellOnEitherSideOfTheOrigin)
{
    for (const Cell& minCell : {Cell{1, 0, 1}, Cell{-2, -1, -2}})
    {
        std::vector<V4> cells;
        StampCellRecords(minCell, cells);
        ASSERT_EQ(cells.size(), kWrapProbes);
        for (int32_t slot = 0; slot < int32_t(kWrapProbes); ++slot)
        {
            const Cell slotAxes{slot % kWrapResolution, (slot / kWrapResolution) % kWrapResolution,
                                slot / (kWrapResolution * kWrapResolution)};
            for (int32_t axis = 0; axis < 3; ++axis)
                EXPECT_EQ(cells[slot][axis],
                          float(minCell[axis] + Wrap(slotAxes[axis] - minCell[axis], kWrapResolution)))
                    << "corner (" << minCell.x << ", " << minCell.y << ", " << minCell.z << ") slot " << slot
                    << " axis " << axis;
        }
    }
}

// GE_DDGIProbeIndex: corner cell plus coordinate is negative on every axis for
// part of this grid.
TEST_F(DDGIBlendComputeTest, ProbeLookupFindsTheSlotThatHoldsTheCellBelowTheOrigin)
{
    ExpectEveryCoordinateFindsItsSlotBelowTheOrigin(SlotSource::FineProbeSlotView);
}

// The default irradiance gather (GE_DDGISampleC0) reads the atlas tile of that slot.
TEST_F(DDGIBlendComputeTest, IrradianceGatherReadsTheTileOfTheCellBelowTheOrigin)
{
    ExpectEveryCoordinateFindsItsSlotBelowTheOrigin(SlotSource::CoarseIrradianceGather);
}

// Every kernel that derives probe slots reads uGridMinCell at the offset and in
// a block of the size that DDGIProbeFeature's records write (their static_asserts).
TEST(DDGIRecordLayout, EveryKernelReadsTheMinCellWhereTheFeatureWritesIt)
{
    struct Expected
    {
        const char* Kernel;
        const char* Block;
        uint32_t CellOffset;
        uint32_t BlockSize;
    };
    constexpr std::array<Expected, 10> kRecords{{{"ddgi_blend", "DDGIParams", 0, 112},
                                                 {"ddgi_depth_blend", "DDGIParams", 0, 112},
                                                 {"ddgi_upload", "DDGIParams", 0, 64},
                                                 {"ddgi_depth_upload", "DDGIParams", 0, 48},
                                                 {"ddgi_classify", "DDGIParams", 80, 96},
                                                 {"ddgi_classify_sw", "DDGIParams", 80, 112},
                                                 {"ddgi_trace_hw", "DDGIParams", 96, 112},
                                                 {"ddgi_trace_sw", "DDGIParams", 96, 128},
                                                 {"ddgi_glossy_resolve", "DDGIVolume", 112, 128},
                                                 {"ddgi_glossy_resolve", "DDGIVolumeFine", 112, 128}}};
    for (const Expected& record : kRecords)
    {
        SCOPED_TRACE(std::string(record.Kernel) + " " + record.Block);
        ShaderPackage package{};
        std::string error;
        ASSERT_TRUE(LoadShaderPkg(std::string("Shaders/") + record.Kernel + ".shaderpkg", ShaderSourceKind::SpirV,
                                  package, &error))
            << error;
        const DescriptorBindingMeta* binding = nullptr;
        for (const auto& set : package.meta.Sets)
            for (const auto& candidate : set.Bindings)
                if (set.Set == 0 && candidate.Name == record.Block)
                    binding = &candidate;
        ASSERT_NE(binding, nullptr) << "no block";
        ASSERT_TRUE(binding->Block.has_value());
        EXPECT_EQ(binding->Block->Size, record.BlockSize);
        const auto cell = std::find_if(binding->Block->Members.begin(), binding->Block->Members.end(),
                                       [](const Member& member) { return member.Name == "uGridMinCell"; });
        ASSERT_NE(cell, binding->Block->Members.end()) << "no uGridMinCell";
        EXPECT_EQ(cell->Offset, record.CellOffset);
    }
}

// The default followed grid has 12 probes on X, so its min corner sits midway
// between two cells. Every snap must still move each slot's cell by one cell.
TEST_F(DDGIBlendComputeTest, FollowedGridSlotCellsStepOneCellPerSnap)
{
    using GameEngine::Engine::Renderer::DDGIProbeFeature;
    using GameEngine::Mathematics::Vector3;
    constexpr int32_t kDivisions = 12;
    constexpr int32_t kSnaps = 41;
    const Vector3 size = DDGIProbeFeature::ComputeFollowGridSize(16.0f, 0.75f);
    int32_t count[3];
    DDGIProbeFeature::ComputeProbeGridLayout(size, kDivisions, count);
    ASSERT_EQ(count[0] % 2, 0) << "the tie needs an even probe count on X";
    const uint32_t probes = static_cast<uint32_t>(count[0] * count[1] * count[2]);
    const double spacing = static_cast<double>(size[0] / static_cast<float>(count[0] - 1));

    std::vector<V4> rays(size_t{probes} * kRays, V4{0, 0, 0, 1});
    std::vector<V4> state(size_t{probes} * kTexels, V4{0, 0, 0, 0});
    std::vector<float> temporal(size_t{probes} * kTexels, 0.0f);
    std::vector<V4> cells(probes, V4{-1.0e30f, -1.0e30f, -1.0e30f, 0});
    const auto rayBuffer = MakeBuffer(rays.data(), rays.size() * sizeof(V4));
    const auto irradiance = MakeBuffer(state.data(), state.size() * sizeof(V4));
    const auto depth = MakeBuffer(state.data(), state.size() * sizeof(V4));
    const auto temporalBuffer = MakeBuffer(temporal.data(), temporal.size() * sizeof(float));
    const auto records = MakeBuffer(cells.data(), cells.size() * sizeof(V4));

    // First snap index of each row: at the origin, about 100 m out, and about 300 km out.
    for (const int64_t firstSnap : {int64_t{-20}, int64_t{34}, int64_t{103125}})
    {
        std::string badSteps;
        Vector3 previousMinCell;
        for (int32_t s = 0; s < kSnaps; ++s)
        {
            // The eye sits a third of a cell past the lattice point it snaps to.
            const double eyeX = (static_cast<double>(firstSnap + s) + 0.3) * spacing;
            const Vector3 eye(static_cast<float>(eyeX), 2.0f, 0.4f);
            const DDGIProbeFeature::ProbeGridSnap snap = DDGIProbeFeature::SnapToProbeGrid(eye, size, kDivisions);
            Params grid = params;
            grid.minCell = {snap.MinCell.x, snap.MinCell.y, snap.MinCell.z, 0};
            for (int axis = 0; axis < 3; ++axis)
            {
                grid.size[axis] = size[axis];
                grid.count[axis] = count[axis];
            }
            grid.count[3] = static_cast<int32_t>(probes);
            grid.dispatch = {0, kRays, probes, 0};
            const auto uniform = MakeBuffer(&grid, sizeof(grid), true);
            DescriptorSetDesc setDesc{};
            setDesc.layout = blend.Layout;
            const auto set = device->CreateDescriptorSet(setDesc);
            device->UpdateBufferBinding(set, Binding(blend, "DDGIParams"), uniform, 0, sizeof(grid));
            device->UpdateStorageBufferBinding(set, Binding(blend, "DDGIRayBufferRO"), rayBuffer, 0,
                                               rays.size() * sizeof(V4));
            device->UpdateStorageBufferBinding(set, Binding(blend, "DDGIIrradianceState"), irradiance, 0,
                                               state.size() * sizeof(V4));
            device->UpdateStorageBufferBinding(set, Binding(blend, "DDGIDepthState"), depth, 0,
                                               state.size() * sizeof(V4));
            device->UpdateStorageBufferBinding(set, Binding(blend, "DDGITemporalState"), temporalBuffer, 0,
                                               temporal.size() * sizeof(float));
            device->UpdateStorageBufferBinding(set, Binding(blend, "DDGIProbeCell"), records, 0,
                                               cells.size() * sizeof(V4));
            auto commands = device->CreateCommandList(IDevice::QueueType::Graphics);
            commands->Begin();
            commands->SetPipeline(blend.Pipeline);
            commands->BindDescriptorSet(0, set, blend.Pipeline);
            commands->Dispatch(probes, 1, 1);
            commands->End();
            device->ExecuteCommandLists({commands.get()});
            device->WaitForIdle();

            const auto* stamped = static_cast<const V4*>(device->MapBuffer(records));
            ASSERT_NE(stamped, nullptr);
            Vector3 minCell(stamped[0][0], stamped[0][1], stamped[0][2]);
            for (uint32_t p = 1; p < probes; ++p)
                for (int axis = 0; axis < 3; ++axis)
                    minCell[axis] = std::min(minCell[axis], stamped[p][axis]);
            device->UnmapBuffer(records);

            if (s > 0)
            {
                const Vector3 step = minCell - previousMinCell;
                if (step.x != 1.0f || step.y != 0.0f || step.z != 0.0f)
                    badSteps += " snap " + std::to_string(firstSnap + s) + " steps (" + std::to_string(step[0]) +
                                "," + std::to_string(step[1]) + "," + std::to_string(step[2]) + ")";
            }
            previousMinCell = minCell;
        }
        EXPECT_TRUE(badSteps.empty()) << "row from snap " << firstSnap << ":" << badSteps;
    }
}

TEST_F(DDGIBlendComputeTest, BackfaceRaysZeroIrradianceWhilePreservingVisibilityDistance)
{
    constexpr float kBackfaceOffset = 2.0f;
    constexpr float kNearHitDistance = 1.25f;
    constexpr float kFarHitDistance = 20.0f;
    constexpr float kSkyMissDistance = -1.0f;
    const float localBound = 1.5f * std::sqrt(12.0f);
    const float volumeDiagonal = std::sqrt(12.0f);

    // Near back-face hit: radiance is 0, encoded w = -(hitT + 2). Both diffuse and
    // reflection depth moments must store hitT (distinct from a -1.0 sky miss).
    Run({0.0f, 0.0f, 0.0f, -(kNearHitDistance + kBackfaceOffset)}, {1.0f, 1.0f, 1.0f, 1.0f}, 32.0f, true);
    ExpectFinite();
    ASSERT_GE(depthResult.size(), kTexels);
    for (size_t texelIndex = 0; texelIndex < kTexels; ++texelIndex)
    {
        EXPECT_FLOAT_EQ(result[texelIndex][0], 0.0f) << "texel " << texelIndex;
        EXPECT_FLOAT_EQ(result[texelIndex][1], 0.0f) << "texel " << texelIndex;
        EXPECT_FLOAT_EQ(result[texelIndex][2], 0.0f) << "texel " << texelIndex;
        EXPECT_NEAR(depthResult[texelIndex][0], kNearHitDistance, kNearHitDistance * 1.0e-4f)
            << "texel " << texelIndex;
        EXPECT_NEAR(depthResult[texelIndex][1], kNearHitDistance * kNearHitDistance,
                    kNearHitDistance * kNearHitDistance * 1.0e-4f)
            << "texel " << texelIndex;
        EXPECT_NEAR(depthResult[texelIndex][2], kNearHitDistance, kNearHitDistance * 1.0e-4f)
            << "texel " << texelIndex;
        EXPECT_NEAR(depthResult[texelIndex][3], kNearHitDistance * kNearHitDistance,
                    kNearHitDistance * kNearHitDistance * 1.0e-4f)
            << "texel " << texelIndex;
    }

    // Far back-face hit: diffuse moments respect the local bound, reflection moments keep true distance.
    Run({0.0f, 0.0f, 0.0f, -(kFarHitDistance + kBackfaceOffset)}, {1.0f, 1.0f, 1.0f, 1.0f}, 32.0f, true);
    ExpectFinite();
    for (size_t texelIndex = 0; texelIndex < kTexels; ++texelIndex)
    {
        EXPECT_FLOAT_EQ(result[texelIndex][0], 0.0f) << "texel " << texelIndex;
        EXPECT_NEAR(depthResult[texelIndex][0], localBound, localBound * 1.0e-4f) << "texel " << texelIndex;
        EXPECT_NEAR(depthResult[texelIndex][1], localBound * localBound, localBound * localBound * 1.0e-4f)
            << "texel " << texelIndex;
        EXPECT_NEAR(depthResult[texelIndex][2], kFarHitDistance, kFarHitDistance * 1.0e-4f) << "texel " << texelIndex;
        EXPECT_NEAR(depthResult[texelIndex][3], kFarHitDistance * kFarHitDistance,
                    kFarHitDistance * kFarHitDistance * 1.0e-4f)
            << "texel " << texelIndex;
    }

    // GE_DDGIValidRay: NaN radiance with a finite back-face distance zeroes radiance while keeping hitT;
    // NaN distance maps to GE_DDGI_RAY_MISS (-1.0) -> localBound / volumeDiagonal.
    const float quietNan = std::numeric_limits<float>::quiet_NaN();
    Run({quietNan, 0.0f, 0.0f, -(kNearHitDistance + kBackfaceOffset)}, {0.0f, 0.0f, 0.0f, 0.0f}, 0.0f, true);
    ExpectFinite();
    for (size_t texelIndex = 0; texelIndex < kTexels; ++texelIndex)
    {
        EXPECT_FLOAT_EQ(result[texelIndex][0], 0.0f) << "texel " << texelIndex;
        EXPECT_NEAR(depthResult[texelIndex][0], kNearHitDistance, kNearHitDistance * 1.0e-4f)
            << "texel " << texelIndex;
        EXPECT_NEAR(depthResult[texelIndex][2], kNearHitDistance, kNearHitDistance * 1.0e-4f)
            << "texel " << texelIndex;
    }
    Run({0.0f, 0.0f, 0.0f, quietNan}, {0.0f, 0.0f, 0.0f, 0.0f}, 0.0f, true);
    ExpectFinite();
    for (size_t texelIndex = 0; texelIndex < kTexels; ++texelIndex)
    {
        EXPECT_NEAR(depthResult[texelIndex][0], localBound, localBound * 1.0e-4f) << "texel " << texelIndex;
        EXPECT_NEAR(depthResult[texelIndex][2], volumeDiagonal, volumeDiagonal * 1.0e-4f) << "texel " << texelIndex;
    }

    // Fine depth blend (ddgi_depth_blend.comp) must decode back-face distances identically to ddgi_blend.
    DDGIShippedKernel depthBlendKernel;
    std::string errorMessage;
    ASSERT_TRUE(LoadDDGIShippedKernel(*device, "ddgi_depth_blend", depthBlendKernel, errorMessage)) << errorMessage;
    constexpr uint32_t kProbeCount = 8;
    constexpr uint32_t kFineTexelCount = 16 * 16;
    std::vector<V4> probeCells(kProbeCount);
    for (uint32_t probeIndex = 0; probeIndex < kProbeCount; ++probeIndex)
    {
        probeCells[probeIndex] = {static_cast<float>(probeIndex % 2), static_cast<float>((probeIndex / 2) % 2),
                                  static_cast<float>(probeIndex / 4), 0.0f};
    }
    const BufferHandle cellRecordsBuffer = MakeUploadInputBuffer(probeCells.data(), probeCells.size() * sizeof(V4), false);

    Params fineDepthParams = params;
    fineDepthParams.dispatch = {0, kRays, kProbeCount, 0};
    fineDepthParams.depth = {1.0f, 14.0f, 0.0f, 0.0f};
    const BufferHandle blendParamsBuffer = MakeUploadInputBuffer(&fineDepthParams, sizeof(fineDepthParams), true);

    // Probe 0 gets near back-face hits; probe 1 gets sky misses.
    std::vector<V4> fineRays(kProbeCount * kRays, V4{0.0f, 0.0f, 0.0f, kSkyMissDistance});
    for (uint32_t rayIndex = 0; rayIndex < kRays; ++rayIndex)
    {
        fineRays[rayIndex] = V4{0.0f, 0.0f, 0.0f, -(kNearHitDistance + kBackfaceOffset)};
    }
    std::vector<V4> initialDepthState(kProbeCount * kFineTexelCount, V4{0.0f, 0.0f, 0.0f, 0.0f});
    const BufferHandle rayBuffer = MakeUploadInputBuffer(fineRays.data(), fineRays.size() * sizeof(V4), false);
    const BufferHandle depthStateBuffer =
        MakeReadbackOutputBuffer(initialDepthState.data(), initialDepthState.size() * sizeof(V4));
    ASSERT_TRUE(cellRecordsBuffer.IsValid() && blendParamsBuffer.IsValid() && rayBuffer.IsValid() &&
                depthStateBuffer.IsValid());

    DescriptorSetDesc blendSetDesc{};
    blendSetDesc.layout = depthBlendKernel.Layout;
    const DescriptorSetHandle depthBlendSet = device->CreateDescriptorSet(blendSetDesc);
    device->UpdateBufferBinding(depthBlendSet, Binding(depthBlendKernel, "DDGIParams"), blendParamsBuffer, 0,
                                sizeof(fineDepthParams));
    device->UpdateStorageBufferBinding(depthBlendSet, Binding(depthBlendKernel, "DDGIRayBufferRO"), rayBuffer, 0,
                                       fineRays.size() * sizeof(V4));
    device->UpdateStorageBufferBinding(depthBlendSet, Binding(depthBlendKernel, "DDGIDepthState"), depthStateBuffer, 0,
                                       initialDepthState.size() * sizeof(V4));
    device->UpdateStorageBufferBinding(depthBlendSet, Binding(depthBlendKernel, "DDGIProbeCellRO"), cellRecordsBuffer,
                                       0, probeCells.size() * sizeof(V4));

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    commandList->Begin();
    commandList->SetPipeline(depthBlendKernel.Pipeline);
    commandList->BindDescriptorSet(0, depthBlendSet, depthBlendKernel.Pipeline);
    commandList->Dispatch(kProbeCount, 1, 1);
    commandList->End();
    device->ExecuteCommandLists({commandList.get()});
    device->WaitForIdle();

    const auto* blendedDepth = static_cast<const V4*>(device->MapBuffer(depthStateBuffer));
    ASSERT_NE(blendedDepth, nullptr);
    for (uint32_t texelIndex = 0; texelIndex < kFineTexelCount; ++texelIndex)
    {
        EXPECT_NEAR(blendedDepth[texelIndex][0], kNearHitDistance, kNearHitDistance * 1.0e-4f)
            << "backface probe texel " << texelIndex;
        EXPECT_NEAR(blendedDepth[texelIndex][1], kNearHitDistance * kNearHitDistance,
                    kNearHitDistance * kNearHitDistance * 1.0e-4f)
            << "backface probe texel " << texelIndex;
        EXPECT_NEAR(blendedDepth[texelIndex][2], kNearHitDistance, kNearHitDistance * 1.0e-4f)
            << "backface probe texel " << texelIndex;
        EXPECT_NEAR(blendedDepth[texelIndex][3], kNearHitDistance * kNearHitDistance,
                    kNearHitDistance * kNearHitDistance * 1.0e-4f)
            << "backface probe texel " << texelIndex;

        const uint32_t missTexelIndex = kFineTexelCount + texelIndex;
        EXPECT_NEAR(blendedDepth[missTexelIndex][0], localBound, localBound * 1.0e-4f)
            << "miss probe texel " << texelIndex;
        EXPECT_NEAR(blendedDepth[missTexelIndex][2], volumeDiagonal, volumeDiagonal * 1.0e-4f)
            << "miss probe texel " << texelIndex;
    }
    device->UnmapBuffer(depthStateBuffer);
}

TEST_F(DDGIBlendComputeTest, RoughReflectionBlendAssignsZeroCoverageToBackfaceRays)
{
    DDGIShippedKernel roughBlendKernel;
    std::string errorMessage;
    ASSERT_TRUE(LoadDDGIShippedKernel(*device, "ddgi_rough_blend", roughBlendKernel, errorMessage)) << errorMessage;

    // GPU boundary: std140 mirror of DDGIRoughBlendParams in ddgi_rough_blend.comp (96 bytes).
    struct RoughBlendParamsGpu
    {
        V4 GridMinWS{0.0f, 0.0f, 0.0f, 0.0f};
        V4 GridSizeWS{2.0f, 2.0f, 2.0f, 0.0f};
        std::array<int32_t, 4> ProbeCount{2, 2, 2, 8};
        V4 Params0{2.0f, 0.0f, 0.97f, 0.0f};
        std::array<uint32_t, 4> Dispatch0{0, kRays, 8, 0};
        V4 Timing{1000.0f / 60.0f, 0.0f, 0.0f, 0.0f};
    };
    static_assert(sizeof(RoughBlendParamsGpu) == 96, "RoughBlendParamsGpu must match DDGIRoughBlendParams std140");

    constexpr uint32_t kProbeCount = 8;
    constexpr float kBackfaceDistance = -(1.25f + 2.0f);
    constexpr float kFrontfaceDistance = 1.25f;

    // Probe 0: canonical back-face rays (zero radiance, encoded w = -3.25).
    // Probe 1: front-face rays (unit radiance, positive w = 1.25 -> full coverage 1.0).
    // Probe 2: back-face w = -3.25 with synthetic non-zero RGB to prove GE_DDGIRayCoverage
    //          returns 0.0 (masking both radiance and coverage even when RGB is non-zero).
    std::vector<V4> inputRays(kProbeCount * kRays, V4{0.0f, 0.0f, 0.0f, kBackfaceDistance});
    for (uint32_t rayIndex = 0; rayIndex < kRays; ++rayIndex)
    {
        inputRays[kRays + rayIndex] = V4{1.0f, 2.0f, 3.0f, kFrontfaceDistance};
        inputRays[2u * kRays + rayIndex] = V4{5.0f, 5.0f, 5.0f, kBackfaceDistance};
    }
    // Cell record w = 1.0 resets temporal history so this tick seeds the output whole.
    std::vector<V4> probeCells(kProbeCount, V4{0.0f, 0.0f, 0.0f, 1.0f});
    std::vector<V4> initialRoughState(kProbeCount * kTexels, V4{0.0f, 0.0f, 0.0f, 0.0f});

    const RoughBlendParamsGpu roughParams{};
    const BufferHandle roughParamsBuffer = MakeUploadInputBuffer(&roughParams, sizeof(roughParams), true);
    const BufferHandle rayBuffer = MakeUploadInputBuffer(inputRays.data(), inputRays.size() * sizeof(V4), false);
    const BufferHandle cellRecordsBuffer =
        MakeUploadInputBuffer(probeCells.data(), probeCells.size() * sizeof(V4), false);
    const BufferHandle roughStateBuffer =
        MakeReadbackOutputBuffer(initialRoughState.data(), initialRoughState.size() * sizeof(V4));
    ASSERT_TRUE(roughParamsBuffer.IsValid() && rayBuffer.IsValid() && cellRecordsBuffer.IsValid() &&
                roughStateBuffer.IsValid());

    DescriptorSetDesc roughSetDesc{};
    roughSetDesc.layout = roughBlendKernel.Layout;
    const DescriptorSetHandle roughBlendSet = device->CreateDescriptorSet(roughSetDesc);
    device->UpdateBufferBinding(roughBlendSet, Binding(roughBlendKernel, "DDGIParams"), roughParamsBuffer, 0,
                                sizeof(roughParams));
    device->UpdateStorageBufferBinding(roughBlendSet, Binding(roughBlendKernel, "DDGIRayBufferRO"), rayBuffer, 0,
                                       inputRays.size() * sizeof(V4));
    device->UpdateStorageBufferBinding(roughBlendSet, Binding(roughBlendKernel, "DDGIRoughState"), roughStateBuffer, 0,
                                       initialRoughState.size() * sizeof(V4));
    device->UpdateStorageBufferBinding(roughBlendSet, Binding(roughBlendKernel, "DDGIProbeCellRO"), cellRecordsBuffer,
                                       0, probeCells.size() * sizeof(V4));

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    commandList->Begin();
    commandList->SetPipeline(roughBlendKernel.Pipeline);
    commandList->BindDescriptorSet(0, roughBlendSet, roughBlendKernel.Pipeline);
    commandList->Dispatch(kProbeCount, 1, 1);
    commandList->End();
    device->ExecuteCommandLists({commandList.get()});
    device->WaitForIdle();

    const auto* roughState = static_cast<const V4*>(device->MapBuffer(roughStateBuffer));
    ASSERT_NE(roughState, nullptr);
    for (uint32_t texelIndex = 0; texelIndex < kTexels; ++texelIndex)
    {
        // Probe 0: back-face rays contribute zero radiance and zero reflection coverage.
        EXPECT_FLOAT_EQ(roughState[texelIndex][0], 0.0f) << "backface probe 0 texel " << texelIndex;
        EXPECT_FLOAT_EQ(roughState[texelIndex][1], 0.0f) << "backface probe 0 texel " << texelIndex;
        EXPECT_FLOAT_EQ(roughState[texelIndex][2], 0.0f) << "backface probe 0 texel " << texelIndex;
        EXPECT_FLOAT_EQ(roughState[texelIndex][3], 0.0f) << "backface probe 0 coverage texel " << texelIndex;

        // Probe 1: front-face rays carry full coverage (1.0) and preserve incoming radiance.
        const uint32_t frontIndex = kTexels + texelIndex;
        EXPECT_NEAR(roughState[frontIndex][0], 1.0f, 1.0e-3f) << "frontface probe 1 texel " << texelIndex;
        EXPECT_NEAR(roughState[frontIndex][1], 2.0f, 2.0e-3f) << "frontface probe 1 texel " << texelIndex;
        EXPECT_NEAR(roughState[frontIndex][2], 3.0f, 3.0e-3f) << "frontface probe 1 texel " << texelIndex;
        EXPECT_NEAR(roughState[frontIndex][3], 1.0f, 1.0e-4f) << "frontface probe 1 coverage texel " << texelIndex;

        // Probe 2: even with non-zero RGB payload, back-face w <= -2 forces GE_DDGIRayCoverage == 0.
        const uint32_t maskedBackIndex = 2u * kTexels + texelIndex;
        EXPECT_FLOAT_EQ(roughState[maskedBackIndex][0], 0.0f) << "masked backface probe 2 texel " << texelIndex;
        EXPECT_FLOAT_EQ(roughState[maskedBackIndex][1], 0.0f) << "masked backface probe 2 texel " << texelIndex;
        EXPECT_FLOAT_EQ(roughState[maskedBackIndex][2], 0.0f) << "masked backface probe 2 texel " << texelIndex;
        EXPECT_FLOAT_EQ(roughState[maskedBackIndex][3], 0.0f)
            << "masked backface probe 2 coverage texel " << texelIndex;
    }
    device->UnmapBuffer(roughStateBuffer);
}

TEST_F(DDGIBlendComputeTest, BackfaceRaysDoNotDarkenActiveProbeIrradianceWhilePreservingDepthMoments)
{
    constexpr uint32_t kProbeCount = 5u;
    constexpr float kBackfaceOffset = 2.0f;
    constexpr float kFrontHitDistance = 2.0f;
    constexpr float kNearBackfaceDistance = 0.75f;
    constexpr float kEncodedBackfaceDistance = -(kNearBackfaceDistance + kBackfaceOffset);
    constexpr V4 kBaselineRadiance{0.8f, 0.5f, 0.3f, kFrontHitDistance};
    constexpr V4 kBackfaceZeroRay{0.0f, 0.0f, 0.0f, kEncodedBackfaceDistance};
    constexpr V4 kBackfaceSyntheticBrightRay{9.0f, 9.0f, 9.0f, kEncodedBackfaceDistance};
    constexpr float kBaselineLuma =
        0.2126f * kBaselineRadiance[0] + 0.7152f * kBaselineRadiance[1] + 0.0722f * kBaselineRadiance[2];

    // Probe 0: 100% front-lit rays at baseline radiance (reference).
    // Probe 1: 75% front-lit rays + 25% single-sided back-face rays (zero RGB, w <= -2);
    //          active probe irradiance must match baseline without darkening while depth moments
    //          still record the near back-face distance.
    // Probe 2: 75% front-lit rays + 25% back-face rays carrying synthetic bright RGB;
    //          proves back-face rays are excluded from irradiance numerator and weight sum alike.
    // Probe 3: 100% single-sided back-face rays (buried probe); irradiance must stay 0 and finite,
    //          and depth moments must decode kNearBackfaceDistance.
    // Probe 4: converged temporal history at baseline radiance receiving the Probe 1 ray mix;
    //          irradiance must stay at baseline with no temporal darkening.
    std::vector<V4> inputRays(kProbeCount * kRays, kBaselineRadiance);
    for (uint32_t rayIndex = 0; rayIndex < kRays; ++rayIndex)
    {
        if (rayIndex % 4u == 0u)
        {
            inputRays[1u * kRays + rayIndex] = kBackfaceZeroRay;
            inputRays[2u * kRays + rayIndex] = kBackfaceSyntheticBrightRay;
            inputRays[4u * kRays + rayIndex] = kBackfaceZeroRay;
        }
        inputRays[3u * kRays + rayIndex] = kBackfaceZeroRay;
    }

    std::vector<V4> initialIrradiance(kProbeCount * kTexels, V4{0.0f, 0.0f, 0.0f, 0.0f});
    std::vector<V4> initialDepth(kProbeCount * kTexels, V4{0.0f, 0.0f, 0.0f, 0.0f});
    std::vector<float> initialTemporal(kProbeCount * kTexels, 0.0f);
    std::vector<V4> probeCells(kProbeCount, V4{-1.0e30f, -1.0e30f, -1.0e30f, 0.0f});
    // Probe 4 keeps its cell record (0, 0, 1) in the 2x2x2 grid so history stays active.
    probeCells[4] = V4{0.0f, 0.0f, 1.0f, 0.0f};
    for (uint32_t texelIndex = 0; texelIndex < kTexels; ++texelIndex)
    {
        const size_t idx = size_t{4u} * kTexels + texelIndex;
        initialIrradiance[idx] =
            V4{kBaselineRadiance[0], kBaselineRadiance[1], kBaselineRadiance[2], kBaselineLuma * kBaselineLuma};
        initialDepth[idx] = V4{kFrontHitDistance, kFrontHitDistance * kFrontHitDistance, kFrontHitDistance,
                               kFrontHitDistance * kFrontHitDistance};
        initialTemporal[idx] = 32.0f;
    }

    Params blendParams = params;
    blendParams.dispatch = {0u, kRays, kProbeCount, 0u};

    const BufferHandle paramsBuffer = MakeUploadInputBuffer(&blendParams, sizeof(blendParams), true);
    const BufferHandle rayBuffer = MakeUploadInputBuffer(inputRays.data(), inputRays.size() * sizeof(V4), false);
    const BufferHandle irradianceBuffer =
        MakeReadbackOutputBuffer(initialIrradiance.data(), initialIrradiance.size() * sizeof(V4));
    const BufferHandle depthBuffer = MakeReadbackOutputBuffer(initialDepth.data(), initialDepth.size() * sizeof(V4));
    const BufferHandle temporalBuffer =
        MakeReadbackOutputBuffer(initialTemporal.data(), initialTemporal.size() * sizeof(float));
    const BufferHandle cellsBuffer = MakeReadbackOutputBuffer(probeCells.data(), probeCells.size() * sizeof(V4));
    ASSERT_TRUE(paramsBuffer.IsValid() && rayBuffer.IsValid() && irradianceBuffer.IsValid() && depthBuffer.IsValid() &&
                temporalBuffer.IsValid() && cellsBuffer.IsValid());

    DescriptorSetDesc setDesc{};
    setDesc.layout = blend.Layout;
    const DescriptorSetHandle blendSet = device->CreateDescriptorSet(setDesc);
    device->UpdateBufferBinding(blendSet, Binding(blend, "DDGIParams"), paramsBuffer, 0, sizeof(blendParams));
    device->UpdateStorageBufferBinding(blendSet, Binding(blend, "DDGIRayBufferRO"), rayBuffer, 0,
                                       inputRays.size() * sizeof(V4));
    device->UpdateStorageBufferBinding(blendSet, Binding(blend, "DDGIIrradianceState"), irradianceBuffer, 0,
                                       initialIrradiance.size() * sizeof(V4));
    device->UpdateStorageBufferBinding(blendSet, Binding(blend, "DDGIDepthState"), depthBuffer, 0,
                                       initialDepth.size() * sizeof(V4));
    device->UpdateStorageBufferBinding(blendSet, Binding(blend, "DDGITemporalState"), temporalBuffer, 0,
                                       initialTemporal.size() * sizeof(float));
    device->UpdateStorageBufferBinding(blendSet, Binding(blend, "DDGIProbeCell"), cellsBuffer, 0,
                                       probeCells.size() * sizeof(V4));

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    commandList->Begin();
    commandList->SetPipeline(blend.Pipeline);
    commandList->BindDescriptorSet(0, blendSet, blend.Pipeline);
    commandList->Dispatch(kProbeCount, 1u, 1u);
    commandList->End();
    device->ExecuteCommandLists({commandList.get()});
    device->WaitForIdle();

    const auto* outIrradiance = static_cast<const V4*>(device->MapBuffer(irradianceBuffer));
    const auto* outDepth = static_cast<const V4*>(device->MapBuffer(depthBuffer));
    ASSERT_NE(outIrradiance, nullptr);
    ASSERT_NE(outDepth, nullptr);

    for (uint32_t texelIndex = 0; texelIndex < kTexels; ++texelIndex)
    {
        const V4& baselineIrr = outIrradiance[texelIndex];
        const V4& mixedIrr = outIrradiance[1u * kTexels + texelIndex];
        const V4& maskedIrr = outIrradiance[2u * kTexels + texelIndex];
        const V4& buriedIrr = outIrradiance[3u * kTexels + texelIndex];
        const V4& convergedIrr = outIrradiance[4u * kTexels + texelIndex];

        for (size_t channel = 0; channel < 4; ++channel)
        {
            EXPECT_TRUE(std::isfinite(baselineIrr[channel])) << "baseline texel " << texelIndex;
            EXPECT_TRUE(std::isfinite(mixedIrr[channel])) << "mixed texel " << texelIndex;
            EXPECT_TRUE(std::isfinite(maskedIrr[channel])) << "masked texel " << texelIndex;
            EXPECT_TRUE(std::isfinite(buriedIrr[channel])) << "buried texel " << texelIndex;
            EXPECT_TRUE(std::isfinite(convergedIrr[channel])) << "converged texel " << texelIndex;
        }

        for (size_t channel = 0; channel < 3; ++channel)
        {
            EXPECT_NEAR(baselineIrr[channel], kBaselineRadiance[channel], 1.0e-3f)
                << "baseline texel " << texelIndex << " channel " << channel;
            EXPECT_NEAR(mixedIrr[channel], baselineIrr[channel], 1.0e-3f)
                << "mixed active probe darkened at texel " << texelIndex << " channel " << channel;
            EXPECT_NEAR(maskedIrr[channel], baselineIrr[channel], 1.0e-3f)
                << "synthetic-RGB backface leaked at texel " << texelIndex << " channel " << channel;
            EXPECT_FLOAT_EQ(buriedIrr[channel], 0.0f)
                << "buried probe non-zero at texel " << texelIndex << " channel " << channel;
            EXPECT_NEAR(convergedIrr[channel], kBaselineRadiance[channel], 1.0e-3f)
                << "converged probe darkened at texel " << texelIndex << " channel " << channel;
        }

        // Probe 1 depth moments still decode kNearBackfaceDistance (0.75) alongside front hits (2.0),
        // pulling the mean strictly below the front-only distance.
        const V4& mixedDepth = outDepth[1u * kTexels + texelIndex];
        EXPECT_GT(mixedDepth[0], kNearBackfaceDistance) << "mixed depth texel " << texelIndex;
        EXPECT_LT(mixedDepth[0], kFrontHitDistance - 0.1f) << "mixed depth ignored backface distance at texel " << texelIndex;
        EXPECT_GT(mixedDepth[2], kNearBackfaceDistance) << "mixed reflection depth texel " << texelIndex;
        EXPECT_LT(mixedDepth[2], kFrontHitDistance - 0.1f)
            << "mixed reflection depth ignored backface distance at texel " << texelIndex;

        // Probe 3 (100% back-face) depth moments equal kNearBackfaceDistance exactly.
        const V4& buriedDepth = outDepth[3u * kTexels + texelIndex];
        EXPECT_NEAR(buriedDepth[0], kNearBackfaceDistance, kNearBackfaceDistance * 1.0e-4f)
            << "buried depth texel " << texelIndex;
        EXPECT_NEAR(buriedDepth[1], kNearBackfaceDistance * kNearBackfaceDistance,
                    kNearBackfaceDistance * kNearBackfaceDistance * 1.0e-4f)
            << "buried depth^2 texel " << texelIndex;
        EXPECT_NEAR(buriedDepth[2], kNearBackfaceDistance, kNearBackfaceDistance * 1.0e-4f)
            << "buried reflection depth texel " << texelIndex;
    }

    device->UnmapBuffer(depthBuffer);
    device->UnmapBuffer(irradianceBuffer);
}
} // namespace
