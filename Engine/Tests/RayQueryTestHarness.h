#pragma once

#include <gtest/gtest.h>

#include "Mathematics/Vector3.h"
#include "RayQueryTestDevice.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "TestTempDir.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace RayQueryTest
{

inline std::vector<uint8_t> CompileRayQueryGlsl(const GameEngine::Rendering::IDevice& device,
                                                const char* source,
                                                const char* name,
                                                const char* tempDirPrefix)
{
    GameEngine::TestUtils::ScopedTempDir cacheDir(GameEngine::TestUtils::MakeUniqueTempDirectory(tempDirPrefix));
    GameEngine::Rendering::ShaderProgramCompileRequest request{};
    request.debugName     = name;
    request.baseDirectory = cacheDir.Path();
    request.cacheRoot     = cacheDir.Path();
    GameEngine::Rendering::ShaderStageCompileSpec stage{};
    stage.stage        = "cs";
    stage.sourcePath   = cacheDir.Path() / name;
    stage.inlineSource = source;
    request.stages.push_back(std::move(stage));

    GameEngine::Rendering::ShaderProgramCompileResult compiled{};
    std::string error;
    if (!GameEngine::Rendering::ShaderCompileService::CompileProgramToCache(
            request, device.PreferredShaderSource(), compiled, &error))
    {
        ADD_FAILURE() << "ShaderCompileService failed: " << error;
        return {};
    }
    const auto it = compiled.stageBytes.find("cs");
    if (it == compiled.stageBytes.end())
    {
        ADD_FAILURE() << "ShaderCompileService produced no cs stage";
        return {};
    }
    return it->second;
}

struct RayInputGPU
{
    GameEngine::Mathematics::Vector3 Origin{};
    float TMin = 0.01f;
    GameEngine::Mathematics::Vector3 Direction{};
    float TMax = 100.0f;
};
static_assert(sizeof(RayInputGPU) == 32u);

struct MaskedRayInputGPU
{
    GameEngine::Mathematics::Vector3 Origin{};
    float TMin = 0.01f;
    GameEngine::Mathematics::Vector3 Direction{};
    float TMax = 100.0f;
    uint32_t CullMask = 0xFFu;
    uint32_t Pad0 = 0u;
    uint32_t Pad1 = 0u;
    uint32_t Pad2 = 0u;
};
static_assert(sizeof(MaskedRayInputGPU) == 48u);

struct RayOutputGPU
{
    uint32_t Hit         = 0u;
    uint32_t CustomIndex = 0u;
    float HitT           = -1.0f;
    uint32_t Padding     = 0u;
};
static_assert(sizeof(RayOutputGPU) == 16u);

struct RayQueryHarness
{
    GameEngine::Rendering::DescriptorSetLayoutDesc Layout{};
    GameEngine::Rendering::PipelineHandle Pipeline{};
    GameEngine::Rendering::BufferHandle RayBuffer{};
    GameEngine::Rendering::BufferHandle OutBuffer{};
    uint32_t MaxRays = 0u;
};

// RAII owner for GPU resources created in acceleration-structure ray-query tests
// so teardown always runs cleanly even after an early ASSERT_* failure.
struct ScopedAsTestResources
{
    std::unique_ptr<GameEngine::Rendering::IDevice> Device;
    GameEngine::Rendering::IAccelerationStructureBackend* Backend = nullptr;
    std::vector<GameEngine::Rendering::TlasSlotHandle> TlasSlots;
    std::vector<GameEngine::Rendering::AccelerationStructureHandle> Blases;
    std::vector<GameEngine::Rendering::BufferHandle> Buffers;
    std::vector<GameEngine::Rendering::PipelineHandle> Pipelines;

    ~ScopedAsTestResources()
    {
        if (!Device)
        {
            return;
        }
        Device->WaitForIdle();
        if (Backend != nullptr)
        {
            for (const GameEngine::Rendering::TlasSlotHandle slot : TlasSlots)
            {
                if (slot.IsValid())
                {
                    Backend->ReleaseTlasSlot(slot);
                }
            }
            for (const GameEngine::Rendering::AccelerationStructureHandle blas : Blases)
            {
                if (blas.IsValid())
                {
                    Backend->DestroyBlas(blas);
                }
            }
            for (uint32_t tick = 0u; tick <= GameEngine::Rendering::IDevice::kMaxSupportedFramesInFlight + 2u; ++tick)
            {
                Backend->CollectGarbage();
            }
        }
        for (const GameEngine::Rendering::PipelineHandle pipeline : Pipelines)
        {
            if (pipeline.IsValid())
            {
                Device->DestroyPipeline(pipeline);
            }
        }
        for (const GameEngine::Rendering::BufferHandle buffer : Buffers)
        {
            if (buffer.IsValid())
            {
                Device->DestroyBuffer(buffer);
            }
        }
        Device->WaitForIdle();
        Device->Shutdown();
    }
};

inline RayQueryHarness CreateRayQueryHarnessFromShader(GameEngine::Rendering::IDevice& device,
                                                       const char* shaderSource,
                                                       size_t rayInputStrideBytes,
                                                       uint32_t maxRays,
                                                       const char* debugPrefix,
                                                       const char* shaderName,
                                                       const char* tempDirPrefix)
{
    using namespace GameEngine::Rendering;

    RayQueryHarness harness{};
    harness.MaxRays = maxRays;

    const std::vector<uint8_t> spv = CompileRayQueryGlsl(device, shaderSource, shaderName, tempDirPrefix);
    EXPECT_FALSE(spv.empty());

    DescriptorBinding rayBinding{};
    rayBinding.binding      = 0u;
    rayBinding.type         = DescriptorType::StorageBuffer;
    rayBinding.shaderStages = kShaderStageCompute;
    DescriptorBinding outBinding{};
    outBinding.binding      = 1u;
    outBinding.type         = DescriptorType::StorageBuffer;
    outBinding.shaderStages = kShaderStageCompute;
    DescriptorBinding tlasBinding{};
    tlasBinding.binding      = 2u;
    tlasBinding.type         = DescriptorType::AccelerationStructure;
    tlasBinding.shaderStages = kShaderStageCompute;
    harness.Layout.bindings  = {rayBinding, outBinding, tlasBinding};

    const std::string prefix(debugPrefix != nullptr ? debugPrefix : "AsRayQuery");
    const std::string raysName = prefix + ".Rays";
    const std::string outName  = prefix + ".Out";

    PipelineDesc pipelineDesc{};
    pipelineDesc.type                 = PipelineType::Compute;
    pipelineDesc.computeShader        = spv;
    pipelineDesc.descriptorSetLayouts = {harness.Layout};
    pipelineDesc.debugName            = prefix.c_str();
    harness.Pipeline                  = device.CreatePipeline(pipelineDesc);
    EXPECT_TRUE(harness.Pipeline.IsValid());

    BufferDesc rayDesc{};
    rayDesc.size        = static_cast<size_t>(maxRays) * rayInputStrideBytes;
    rayDesc.usage       = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst);
    rayDesc.memoryUsage = BufferMemoryUsage::Upload;
    rayDesc.debugName   = raysName.c_str();
    harness.RayBuffer   = device.CreateBuffer(rayDesc);
    EXPECT_TRUE(harness.RayBuffer.IsValid());

    BufferDesc outDesc{};
    outDesc.size        = static_cast<size_t>(maxRays) * sizeof(RayOutputGPU);
    outDesc.usage       = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc);
    outDesc.memoryUsage = BufferMemoryUsage::Readback;
    outDesc.debugName   = outName.c_str();
    harness.OutBuffer   = device.CreateBuffer(outDesc);
    EXPECT_TRUE(harness.OutBuffer.IsValid());
    return harness;
}

inline void DestroyRayQueryHarness(GameEngine::Rendering::IDevice& device, RayQueryHarness& harness)
{
    device.WaitForIdle();
    if (harness.Pipeline.IsValid())
        device.DestroyPipeline(harness.Pipeline);
    if (harness.RayBuffer.IsValid())
        device.DestroyBuffer(harness.RayBuffer);
    if (harness.OutBuffer.IsValid())
        device.DestroyBuffer(harness.OutBuffer);
    harness = {};
}

inline RayQueryHarness CreateRayQueryHarness(GameEngine::Rendering::IDevice& device,
                                             uint32_t maxRays,
                                             const char* debugPrefix,
                                             const char* shaderName,
                                             const char* tempDirPrefix)
{
    static constexpr const char* kShader = R"(
#version 460
#extension GL_EXT_ray_query : require
layout(local_size_x = 1) in;

struct RayInput
{
    vec4 OriginAndTMin;
    vec4 DirectionAndTMax;
};

struct RayOutput
{
    uint Hit;
    uint CustomIndex;
    float HitT;
    uint Padding;
};

layout(std430, set = 0, binding = 0) readonly buffer Rays { RayInput Items[]; } uRays;
layout(std430, set = 0, binding = 1) writeonly buffer Results { RayOutput Items[]; } uOut;
layout(set = 0, binding = 2) uniform accelerationStructureEXT uTlas;

void main()
{
    uint rayIndex = gl_GlobalInvocationID.x;
    RayInput inputRay = uRays.Items[rayIndex];
    rayQueryEXT query;
    rayQueryInitializeEXT(query, uTlas, gl_RayFlagsOpaqueEXT, 0xFFu,
                          inputRay.OriginAndTMin.xyz, inputRay.OriginAndTMin.w,
                          inputRay.DirectionAndTMax.xyz, inputRay.DirectionAndTMax.w);
    while (rayQueryProceedEXT(query))
    {
    }
    RayOutput result;
    result.Padding = 0u;
    if (rayQueryGetIntersectionTypeEXT(query, true) == gl_RayQueryCommittedIntersectionTriangleEXT)
    {
        result.Hit = 1u;
        result.CustomIndex = uint(rayQueryGetIntersectionInstanceCustomIndexEXT(query, true));
        result.HitT = rayQueryGetIntersectionTEXT(query, true);
    }
    else
    {
        result.Hit = 0u;
        result.CustomIndex = 0u;
        result.HitT = -1.0;
    }
    uOut.Items[rayIndex] = result;
}
)";
    return CreateRayQueryHarnessFromShader(device, kShader, sizeof(RayInputGPU), maxRays, debugPrefix, shaderName,
                                           tempDirPrefix);
}

inline RayQueryHarness CreateRayQueryHarness(ScopedAsTestResources& res,
                                             uint32_t maxRays,
                                             const char* debugPrefix,
                                             const char* shaderName,
                                             const char* tempDirPrefix)
{
    RayQueryHarness harness = CreateRayQueryHarness(*res.Device, maxRays, debugPrefix, shaderName, tempDirPrefix);
    res.Pipelines.push_back(harness.Pipeline);
    res.Buffers.push_back(harness.RayBuffer);
    res.Buffers.push_back(harness.OutBuffer);
    return harness;
}

inline RayQueryHarness CreateMaskedRayQueryHarness(GameEngine::Rendering::IDevice& device,
                                                   uint32_t maxRays,
                                                   const char* debugPrefix,
                                                   const char* shaderName,
                                                   const char* tempDirPrefix)
{
    static constexpr const char* kShader = R"(
#version 460
#extension GL_EXT_ray_query : require
layout(local_size_x = 1) in;

struct MaskedRayInput
{
    vec4 OriginAndTMin;
    vec4 DirectionAndTMax;
    uvec4 CullMaskAndPad;
};

struct RayOutput
{
    uint Hit;
    uint CustomIndex;
    float HitT;
    uint Padding;
};

layout(std430, set = 0, binding = 0) readonly buffer Rays { MaskedRayInput Items[]; } uRays;
layout(std430, set = 0, binding = 1) writeonly buffer Results { RayOutput Items[]; } uOut;
layout(set = 0, binding = 2) uniform accelerationStructureEXT uTlas;

void main()
{
    uint rayIndex = gl_GlobalInvocationID.x;
    MaskedRayInput inputRay = uRays.Items[rayIndex];
    rayQueryEXT query;
    rayQueryInitializeEXT(query, uTlas, gl_RayFlagsOpaqueEXT, inputRay.CullMaskAndPad.x,
                          inputRay.OriginAndTMin.xyz, inputRay.OriginAndTMin.w,
                          inputRay.DirectionAndTMax.xyz, inputRay.DirectionAndTMax.w);
    while (rayQueryProceedEXT(query))
    {
    }
    RayOutput result;
    result.Padding = 0u;
    if (rayQueryGetIntersectionTypeEXT(query, true) == gl_RayQueryCommittedIntersectionTriangleEXT)
    {
        result.Hit = 1u;
        result.CustomIndex = uint(rayQueryGetIntersectionInstanceCustomIndexEXT(query, true));
        result.HitT = rayQueryGetIntersectionTEXT(query, true);
    }
    else
    {
        result.Hit = 0u;
        result.CustomIndex = 0u;
        result.HitT = -1.0;
    }
    uOut.Items[rayIndex] = result;
}
)";
    return CreateRayQueryHarnessFromShader(device, kShader, sizeof(MaskedRayInputGPU), maxRays, debugPrefix, shaderName,
                                           tempDirPrefix);
}

inline std::vector<RayOutputGPU> TraceRaysRaw(GameEngine::Rendering::IDevice& device,
                                              const RayQueryHarness& harness,
                                              GameEngine::Rendering::TlasSlotHandle tlasSlot,
                                              const void* rayData,
                                              size_t rayCount,
                                              size_t rayStrideBytes,
                                              const char* setDebugName)
{
    using namespace GameEngine::Rendering;

    EXPECT_LE(rayCount, harness.MaxRays);
    device.UpdateBuffer(harness.RayBuffer, 0u, rayCount * rayStrideBytes, rayData);

    DescriptorSetDesc setDesc{};
    setDesc.layout               = harness.Layout;
    setDesc.debugName            = setDebugName;
    const DescriptorSetHandle ds = device.CreateDescriptorSet(setDesc);
    EXPECT_TRUE(ds.IsValid());
    device.UpdateStorageBufferBinding(ds, 0u, harness.RayBuffer, 0u,
                                      static_cast<size_t>(harness.MaxRays) * rayStrideBytes);
    device.UpdateStorageBufferBinding(ds, 1u, harness.OutBuffer, 0u,
                                      static_cast<size_t>(harness.MaxRays) * sizeof(RayOutputGPU));
    device.UpdateAccelerationStructureBinding(ds, 2u, tlasSlot);

    auto commandList = device.CreateCommandList(IDevice::QueueType::Graphics);
    EXPECT_NE(commandList, nullptr);
    commandList->Begin();
    commandList->SetPipeline(harness.Pipeline);
    commandList->BindDescriptorSet(0u, ds, harness.Pipeline);
    commandList->Dispatch(static_cast<uint32_t>(rayCount), 1u, 1u);
    commandList->End();
    device.ExecuteCommandLists({commandList.get()});
    device.WaitForIdle();

    std::vector<RayOutputGPU> results(rayCount);
    const void* mapped = device.MapBuffer(harness.OutBuffer);
    EXPECT_NE(mapped, nullptr);
    if (mapped != nullptr)
    {
        std::memcpy(results.data(), mapped, rayCount * sizeof(RayOutputGPU));
        device.UnmapBuffer(harness.OutBuffer);
    }
    device.DestroyDescriptorSet(ds);
    return results;
}

inline std::vector<RayOutputGPU> TraceRays(GameEngine::Rendering::IDevice& device,
                                           const RayQueryHarness& harness,
                                           GameEngine::Rendering::TlasSlotHandle tlasSlot,
                                           std::span<const RayInputGPU> rays,
                                           const char* setDebugName)
{
    return TraceRaysRaw(device, harness, tlasSlot, rays.data(), rays.size(), sizeof(RayInputGPU), setDebugName);
}

inline std::vector<RayOutputGPU> TraceMaskedRays(GameEngine::Rendering::IDevice& device,
                                                 const RayQueryHarness& harness,
                                                 GameEngine::Rendering::TlasSlotHandle tlasSlot,
                                                 std::span<const MaskedRayInputGPU> rays,
                                                 const char* setDebugName)
{
    return TraceRaysRaw(device, harness, tlasSlot, rays.data(), rays.size(), sizeof(MaskedRayInputGPU), setDebugName);
}

}  // namespace RayQueryTest
