// Invariant positions on the Metal device. The depth prepass and the color pass draw one mesh with
// two vertex programs that compute gl_Position with one expression chain, and the color pass keeps
// a fragment only where its depth is GreaterOrEqual the prepass depth (reverse-Z).

#include <gtest/gtest.h>

#include "Mathematics/MatrixOps.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/ReverseZ.h"

#include "MetalTestDevice.h"
#include "TestGlslCompile.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

#if RENDERING_HAS_SHADERC

using namespace GameEngine;
using namespace GameEngine::Rendering;
using Tests::CompileGlsl;
using Tests::CreateHeadlessMetalDevice;

namespace
{

constexpr uint32_t kTargetDim = 160;

// The position chain of camera_relative.glsl: the instance's model matrix, its sector offset from
// the render origin, then the camera's rebased view-projection.
constexpr const char* kChain = R"(#version 450
invariant gl_Position;
struct Instance
{
    mat4 model;
    ivec4 sector;
};
layout(std430, set = 0, binding = 0) readonly buffer Positions { float values[]; } Pos;
layout(std430, set = 0, binding = 1) readonly buffer Instances { Instance values[]; } Inst;
layout(std140, set = 0, binding = 2) uniform Camera
{
    mat4 viewProjRel;
    ivec4 originSector;
} Cam;
vec3 LoadPosition()
{
    uint i = uint(gl_VertexIndex) * 3u;
    return vec3(Pos.values[i], Pos.values[i + 1u], Pos.values[i + 2u]);
}
vec4 ClipFromSectorLocal(vec3 position, uint index)
{
    vec4 sectorLocal = Inst.values[index].model * vec4(position, 1.0);
    vec3 rel = vec3(Inst.values[index].sector.xyz - Cam.originSector.xyz) * 1024.0 + sectorLocal.xyz;
    return Cam.viewProjRel * vec4(rel, 1.0);
}
)";

// The shared depth program: the chain only.
constexpr const char* kDepthMain = R"(
void main()
{
    gl_Position = ClipFromSectorLocal(LoadPosition(), uint(gl_InstanceIndex));
}
)";

// A material program: a vertex modifier that reads the model origin for another output and
// returns its input, then the same chain.
constexpr const char* kMaterialMain = R"(
layout(location = 0) out vec3 vOrigin;
vec3 ModifyVertex(vec3 position, uint index)
{
    vOrigin = Inst.values[index].model[3].xyz + vec3(Inst.values[index].sector.xyz) * 1024.0;
    return position;
}
void main()
{
    uint index = uint(gl_InstanceIndex);
    gl_Position = ClipFromSectorLocal(ModifyVertex(LoadPosition(), index), index);
}
)";

constexpr const char* kDepthFragment = R"(#version 450
layout(location = 0) out vec4 outColor;
void main() { outColor = vec4(0.0); }
)";

constexpr const char* kMaterialFragment = R"(#version 450
layout(location = 0) in vec3 vOrigin;
layout(location = 0) out vec4 outColor;
void main() { outColor = vec4(1.0, fract(vOrigin.y), 0.0, 1.0); }
)";

// The std430 Instance element of kChain. Sector is the GLSL ivec4, so it stays a raw int array.
struct InstanceBlock
{
    Mathematics::Matrix4x4 Model;
    int32_t Sector[4];
};

// The std140 Camera block of kChain. OriginSector is the GLSL ivec4, so it stays a raw int array.
struct CameraBlock
{
    Mathematics::Matrix4x4 ViewProjRel;
    int32_t OriginSector[4];
};

static_assert(sizeof(Mathematics::Vector3) == 3 * sizeof(float), "positions upload as a tight float array");

constexpr int kTrunkSegments = 24;
constexpr int kTrunkRings = 12;

// One corner of the trunk: ring 0 is at the base, ring kTrunkRings at the top, 3 m up.
Mathematics::Vector3 TrunkPoint(int segment, int ring)
{
    const float height = static_cast<float>(ring) / kTrunkRings;
    const float angle = 2.0f * std::numbers::pi_v<float> * static_cast<float>(segment) / kTrunkSegments;
    const float radius = 0.25f * (1.0f - 0.3f * height) + 0.02f * std::sin(5.0f * angle + 3.0f * height);
    return Mathematics::Vector3(radius * std::cos(angle), 3.0f * height, radius * std::sin(angle));
}

// A tapered trunk, 3 m tall, as a triangle list.
std::vector<Mathematics::Vector3> TrunkTriangles()
{
    std::vector<Mathematics::Vector3> corners;
    for (int ring = 0; ring < kTrunkRings; ++ring)
    {
        for (int segment = 0; segment < kTrunkSegments; ++segment)
        {
            const Mathematics::Vector3 a = TrunkPoint(segment, ring);
            const Mathematics::Vector3 b = TrunkPoint(segment + 1, ring);
            const Mathematics::Vector3 c = TrunkPoint(segment + 1, ring + 1);
            const Mathematics::Vector3 d = TrunkPoint(segment, ring + 1);
            corners.insert(corners.end(), {a, b, c, a, c, d});
        }
    }
    return corners;
}

BufferHandle CreateBufferWithData(IDevice& device, uint32_t usage, const void* data, size_t size)
{
    BufferDesc desc{};
    desc.size = size;
    desc.usage = usage;
    const BufferHandle buffer = device.CreateBuffer(desc);
    if (buffer.IsValid())
        device.UpdateBuffer(buffer, 0, size, data);
    return buffer;
}

TextureHandle CreateTarget(IDevice& device, TextureFormat format, TextureUsage usage)
{
    TextureDesc desc{};
    desc.width = kTargetDim;
    desc.height = kTargetDim;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = static_cast<uint32_t>(usage | TextureUsage::TransferSrc);
    return device.CreateTexture(desc);
}

BufferHandle CreateReadback(IDevice& device)
{
    BufferDesc desc{};
    desc.size = static_cast<size_t>(kTargetDim) * kTargetDim * 4;
    desc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
    return device.CreateBuffer(desc);
}

std::vector<uint32_t> ReadWords(IDevice& device, BufferHandle buffer)
{
    std::vector<uint32_t> words(static_cast<size_t>(kTargetDim) * kTargetDim);
    const void* mapped = device.MapBuffer(buffer);
    if (mapped != nullptr)
    {
        std::memcpy(words.data(), mapped, words.size() * sizeof(uint32_t));
        device.UnmapBuffer(buffer);
    }
    return words;
}

// A pipeline that draws to an RGBA8 color target and tests depth with reverse-Z NearerOrEqual.
// It writes depth only when depthWrite is true.
PipelineHandle CreateDepthTestedPipeline(IDevice& device, const DescriptorSetLayoutDesc& layout,
                                         const std::vector<uint8_t>& vertex, const std::vector<uint8_t>& fragment,
                                         bool depthWrite, const char* name)
{
    PipelineDesc desc{};
    desc.type = PipelineType::Graphics;
    desc.vertexShader = vertex;
    desc.pixelShader = fragment;
    desc.descriptorSetLayouts = {layout};
    desc.colorAttachmentFormats = {static_cast<uint32_t>(TextureFormat::RGBA8_UNORM)};
    desc.depthAttachmentFormat = static_cast<uint32_t>(TextureFormat::D32_FLOAT);
    desc.rasterizationState.cullMode = CullModeFlagBits::None;
    desc.depthStencilState.depthTestEnable = true;
    desc.depthStencilState.depthWriteEnable = depthWrite;
    desc.depthStencilState.depthCompareOp = ReverseZ::kNearerOrEqual;
    desc.debugName = name;
    return device.CreatePipeline(desc);
}

// Records one pass that clears the color and depth targets, then draws the mesh once with each
// pipeline in order.
void RecordPass(CommandList& cl, TextureHandle color, TextureHandle depth, DescriptorSetHandle set,
                uint32_t vertexCount, std::initializer_list<PipelineHandle> pipelines)
{
    RenderPassDesc pass{};
    pass.colorTargets[0] = color;
    pass.colorTargetCount = 1;
    pass.clearColor[0] = true;
    pass.clearColorValue[0].b = 0.0f;
    pass.clearColorValue[0].a = 0.0f;
    pass.depthTarget = depth;
    pass.clearDepth = true;
    pass.clearDepthValue = ReverseZ::kClearFar;
    cl.BeginRenderPass(pass);
    cl.SetViewport(0.0f, 0.0f, static_cast<float>(kTargetDim), static_cast<float>(kTargetDim));
    cl.SetScissor(0, 0, kTargetDim, kTargetDim);
    for (const PipelineHandle pipeline : pipelines)
    {
        cl.SetPipeline(pipeline);
        cl.BindDescriptorSet(0, set, pipeline);
        cl.Draw(vertexCount);
    }
    cl.EndRenderPass();
}

} // namespace

// The material program reads the model origin before the chain. Without preserved invariance the
// Metal compiler can sum the model transform in another order there, so its depth differs from the
// depth program's in the last bits and the color pass drops pixels the prepass wrote.
TEST(MetalInvariantPosition, TwoProgramsWithOnePositionChainWriteTheSameDepth)
{
    auto device = CreateHeadlessMetalDevice();
    if (!device)
        GTEST_SKIP() << "No Metal device: this test draws on the GPU";

    const std::vector<uint8_t> depthVertex =
        CompileGlsl((std::string(kChain) + kDepthMain).c_str(), shaderc_vertex_shader, "depth.vert");
    const std::vector<uint8_t> materialVertex =
        CompileGlsl((std::string(kChain) + kMaterialMain).c_str(), shaderc_vertex_shader, "material.vert");
    const std::vector<uint8_t> depthFragment = CompileGlsl(kDepthFragment, shaderc_fragment_shader, "depth.frag");
    const std::vector<uint8_t> materialFragment =
        CompileGlsl(kMaterialFragment, shaderc_fragment_shader, "material.frag");
    ASSERT_FALSE(depthVertex.empty() || materialVertex.empty() || depthFragment.empty() || materialFragment.empty());

    // The trunk is turned, scaled 1.7 and moved tens of meters from its sector's origin; the
    // camera looks at it from off its axes.
    const std::vector<Mathematics::Vector3> trunk = TrunkTriangles();
    const uint32_t vertexCount = static_cast<uint32_t>(trunk.size());
    const Mathematics::Vector3 translation(23.4f, 1.3f, 37.9f);
    const Mathematics::Vector3 target(23.4f, 3.7f, 37.9f);
    const Mathematics::Vector3 eye(27.5f, 5.6f, 43.2f);
    InstanceBlock instance{};
    instance.Model = Mathematics::MakeTranslation(translation) * Mathematics::MakeRotationY(0.7f) *
                     Mathematics::MakeRotationX(0.35f) * Mathematics::MakeScale(Mathematics::Vector3(1.7f, 1.7f, 1.7f));
    instance.Sector[0] = 3;
    instance.Sector[2] = -2;
    CameraBlock camera{};
    camera.ViewProjRel = Mathematics::MakePerspectiveLH_ZO_ReverseZ(0.85f, 1.0f, 0.1f, 1000.0f) *
                         Mathematics::MakeLookAtLH(eye, target, Mathematics::Vector3(0.0f, 1.0f, 0.0f));
    camera.OriginSector[0] = 3;
    camera.OriginSector[2] = -2;

    const uint32_t storage = static_cast<uint32_t>(BufferUsage::Storage);
    const BufferHandle positions = CreateBufferWithData(*device, storage, trunk.data(), trunk.size() * sizeof(Mathematics::Vector3));
    const BufferHandle instances = CreateBufferWithData(*device, storage, &instance, sizeof(instance));
    const BufferHandle cameraBuffer =
        CreateBufferWithData(*device, static_cast<uint32_t>(BufferUsage::Uniform), &camera, sizeof(camera));
    ASSERT_TRUE(positions.IsValid() && instances.IsValid() && cameraBuffer.IsValid());

    DescriptorSetLayoutDesc layout{};
    for (uint32_t binding = 0; binding < 3; ++binding)
    {
        DescriptorBinding entry{};
        entry.binding = binding;
        entry.type = binding == 2 ? DescriptorType::UniformBuffer : DescriptorType::StorageBuffer;
        entry.shaderStages = kShaderStageVertex;
        layout.bindings.push_back(entry);
    }
    DescriptorSetDesc setDesc{};
    setDesc.layout = layout;
    setDesc.debugName = "InvariantPositionSet";
    const DescriptorSetHandle set = device->CreateDescriptorSet(setDesc);
    ASSERT_TRUE(set.IsValid());
    device->UpdateBufferBinding(set, 0, positions, 0, trunk.size() * sizeof(Mathematics::Vector3));
    device->UpdateBufferBinding(set, 1, instances, 0, sizeof(instance));
    device->UpdateBufferBinding(set, 2, cameraBuffer, 0, sizeof(camera));

    const PipelineHandle depthPipeline =
        CreateDepthTestedPipeline(*device, layout, depthVertex, depthFragment, true, "InvariantDepth");
    const PipelineHandle materialDepthPipeline =
        CreateDepthTestedPipeline(*device, layout, materialVertex, materialFragment, true, "InvariantMaterialDepth");
    const PipelineHandle materialColorPipeline =
        CreateDepthTestedPipeline(*device, layout, materialVertex, materialFragment, false, "InvariantMaterialColor");
    ASSERT_TRUE(depthPipeline.IsValid() && materialDepthPipeline.IsValid() && materialColorPipeline.IsValid());

    const TextureHandle color = CreateTarget(*device, TextureFormat::RGBA8_UNORM, TextureUsage::RenderTarget);
    std::array<TextureHandle, 3> depths{};
    std::array<BufferHandle, 3> readbacks{};
    for (size_t i = 0; i < depths.size(); ++i)
    {
        depths[i] = CreateTarget(*device, TextureFormat::D32_FLOAT, TextureUsage::DepthStencil);
        readbacks[i] = CreateReadback(*device);
        ASSERT_TRUE(depths[i].IsValid() && readbacks[i].IsValid());
    }
    ASSERT_TRUE(color.IsValid());

    auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    // Each program alone, then the prepass with the color pass tested against it.
    RecordPass(*cl, color, depths[0], set, vertexCount, {depthPipeline});
    cl->CopyTextureToBuffer(depths[0], readbacks[0], kTargetDim, kTargetDim);
    RecordPass(*cl, color, depths[1], set, vertexCount, {materialDepthPipeline});
    cl->CopyTextureToBuffer(depths[1], readbacks[1], kTargetDim, kTargetDim);
    RecordPass(*cl, color, depths[2], set, vertexCount, {depthPipeline, materialColorPipeline});
    cl->CopyTextureToBuffer(color, readbacks[2], kTargetDim, kTargetDim);
    cl->End();
    device->ExecuteCommandLists({cl.get()});
    device->WaitForIdle();

    const std::vector<uint32_t> depthOnly = ReadWords(*device, readbacks[0]);
    const std::vector<uint32_t> materialOnly = ReadWords(*device, readbacks[1]);
    const std::vector<uint32_t> colorPass = ReadWords(*device, readbacks[2]);
    uint32_t covered = 0;
    uint32_t differing = 0;
    uint32_t dropped = 0;
    for (size_t i = 0; i < depthOnly.size(); ++i)
    {
        // The depth target clears to 0 (reverse-Z far); the color pass writes red 255.
        covered += depthOnly[i] != 0u ? 1u : 0u;
        differing += depthOnly[i] != materialOnly[i] ? 1u : 0u;
        dropped += (depthOnly[i] != 0u && (colorPass[i] & 0xFFu) == 0u) ? 1u : 0u;
    }
    RecordProperty("covered", static_cast<int>(covered));
    RecordProperty("differingDepth", static_cast<int>(differing));
    RecordProperty("dropped", static_cast<int>(dropped));
    EXPECT_GT(covered, 1000u) << "the trunk must cover the target";
    EXPECT_EQ(differing, 0u) << "of " << covered << " covered pixels";
    EXPECT_EQ(dropped, 0u) << "of " << covered << " covered pixels";

    for (const PipelineHandle pipeline : {depthPipeline, materialDepthPipeline, materialColorPipeline})
        device->DestroyPipeline(pipeline);
    for (size_t i = 0; i < depths.size(); ++i)
    {
        device->DestroyTexture(depths[i]);
        device->DestroyBuffer(readbacks[i]);
    }
    device->DestroyTexture(color);
    device->DestroyDescriptorSet(set);
    for (const BufferHandle buffer : {positions, instances, cameraBuffer})
        device->DestroyBuffer(buffer);
    device->Shutdown();
}

#endif // RENDERING_HAS_SHADERC
