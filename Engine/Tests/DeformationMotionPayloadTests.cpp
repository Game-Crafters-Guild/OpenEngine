// The motion payload's two reconstruction lanes, proved by rendering.
//
// The composed motion variant builds its vector from three things the producer
// puts in the per-view block and one the rasterizer gives it: the viewport rect
// gl_FragCoord is measured against, this frame's temporal jitter as a
// viewport-UV offset, the previous endpoint's unjittered clip position, and the
// fragment's own raster position. The jitter lane has a sign, and a sign
// convention is not provable by reading either side of it — the rect is
// top-left before the backend's negative-height flip, the jitter is added in
// Y-up normalized device coordinates and consumed in a Y-down viewport UV, and
// getting either backwards produces a plausible vector that is wrong by twice
// the jitter.
//
// So this renders. A known point is projected through the production
// ApplyNdcJitter so that its jittered raster position lands exactly on a pixel
// centre; that pixel's payload must then carry the delta between the point's
// UNJITTERED viewport UV and its previous endpoint's — the value the temporal
// resolve and the reflection reprojection both index by. The run is repeated
// with the jitter negated, so a flipped sign fails on one arm or the other
// whatever the magnitude.
//
// What is real here and what is not: the payload arithmetic is the shipped
// include (motion_vector_payload.glsl over screen_position.glsl), the block is
// the shipped declaration (deformation_motion.glsl), the block's contents come
// from the production BuildDeformationMotionParams, and the viewport is set
// through the same CommandList call the producer's pass makes. The probe stages
// are written here: this suite pins the conversion, not the adapter's varying
// packing, which its own suite pins.
//
// The second probe draws a static surface through the shipped emit
// (deformation_motion_emit.glsl) near the origin and 300 km out. The two arms
// raster the same geometry, so the far arm must write the near arm's payload.

#include <gtest/gtest.h>

#include "Engine/Rendering/AntiAliasing.h"
#include "Engine/Rendering/DeformationMotionParams.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/ViewTemporalHistory.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "SharedHeadlessDevice.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifndef GE_RENDERER_REPO_ROOT
#error "GE_RENDERER_REPO_ROOT must be defined by CMake (source anchoring for shader contracts)"
#endif

using namespace GameEngine;
using namespace GameEngine::Rendering;
using GameEngine::Engine::Renderer::ApplyNdcJitter;
using GameEngine::Engine::Renderer::BuildDeformationMotionParams;
using GameEngine::Engine::Renderer::DeformationMotionEndpoint;
using GameEngine::Engine::Renderer::DeformationMotionParamsGPU;
using GameEngine::Engine::Renderer::DeformationMotionRaster;
using GameEngine::Engine::Renderer::SetCameraEye;
using GameEngine::Engine::Renderer::ViewTemporalSample;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::Vector3Int;
using GameEngine::Mathematics::WorldPosition;

namespace
{
namespace fs = std::filesystem;

constexpr uint32_t kWidth = 64;
constexpr uint32_t kHeight = 32;
// The pixel the probe reads back. Off-centre on both axes so a swapped or
// mirrored axis cannot pass by symmetry.
constexpr uint32_t kProbeX = 19;
constexpr uint32_t kProbeY = 7;

// The half-open jitter range temporal anti-aliasing rotates through, in texels.
constexpr float kJitterTexelsX = 0.37f;
constexpr float kJitterTexelsY = -0.21f;

// Mirrors GE_YUpNdcToViewportUV (Shaders/Includes/screen_position.glsl). The
// oracle is this conversion applied to values the test computes itself, never
// to anything the shader produced.
struct Vec2
{
    float X = 0.0f;
    float Y = 0.0f;
};

Vec2 YUpNdcToViewportUV(Vec2 ndc)
{
    return {ndc.X * 0.5f + 0.5f, 1.0f - (ndc.Y * 0.5f + 0.5f)};
}

Vec2 ViewportUVToYUpNdc(Vec2 uv)
{
    return {uv.X * 2.0f - 1.0f, (1.0f - uv.Y) * 2.0f - 1.0f};
}

const char* kProbeVertexSource = R"(#version 450
// The three packed components the motion variant's vertex stage emits, on the
// locations and components the adapter uses.
layout(location = 0, component = 2) out vec2 vMotionPrevClipXY;
layout(location = 2, component = 3) out float vMotionPrevClipZ;
layout(location = 15, component = 3) out float vMotionPrevClipW;

layout(push_constant) uniform ProbePush
{
    vec4 uPrevClip;
} Probe;

void main()
{
    // Full-target triangle: every pixel of the target is covered, so the probe
    // pixel's fragment exists and carries its own raster position.
    vec2 corner = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(corner * 2.0 - 1.0, 0.5, 1.0);
    vMotionPrevClipXY = Probe.uPrevClip.xy;
    vMotionPrevClipZ = Probe.uPrevClip.z;
    vMotionPrevClipW = Probe.uPrevClip.w;
}
)";

const char* kProbeFragmentSource = R"(#version 450
layout(location = 0) out vec4 oMotion;

layout(location = 0, component = 2) in vec2 vMotionPrevClipXY;
layout(location = 2, component = 3) in float vMotionPrevClipZ;
layout(location = 15, component = 3) in float vMotionPrevClipW;

#include "deformation_motion.glsl"
#include "motion_vector_payload.glsl"

void main()
{
    GE_ScreenRect viewport;
    viewport.originPx = MotionParams.uMotionViewportRect.xy;
    viewport.sizePx = MotionParams.uMotionViewportRect.zw;
    oMotion = GE_MotionVectorPayload(
        viewport, MotionParams.uMotionJitterUv.xy,
        vec4(vMotionPrevClipXY, vMotionPrevClipZ, vMotionPrevClipW));
}
)";

// A static triangle in an instance sector, drawn like the motion variant draws
// a deforming surface: the shipped emit writes the previous endpoint, and the
// shipped camera-relative chain writes the raster position that carries the
// current endpoint to the fragment.
const char* kStaticSurfaceVertexSource = R"(#version 450
layout(location = 0, component = 2) out vec2 vMotionPrevClipXY;
layout(location = 2, component = 3) out float vMotionPrevClipZ;
layout(location = 15, component = 3) out float vMotionPrevClipW;

layout(set = 0, binding = 5) uniform CameraUBO {
#include "camera_ubo_fields.glsl"
} Cam;

#include "camera_relative.glsl"
#include "deformation_motion_emit.glsl"

layout(push_constant) uniform SurfacePush
{
    vec4 uCorners[3]; // xyz = sector-local corner positions
    ivec4 uSector;    // xyz = the surface's sector
} Surface;

void main()
{
    vec3 sectorLocal = Surface.uCorners[gl_VertexIndex].xyz;
    ge_EmitPreviousDeformationEndpoint(sectorLocal, Surface.uSector.xyz, 0u);
    vec3 fullWorld;
    vec3 relWorld;
    gl_Position = GE_ClipFromSectorLocal(sectorLocal, Surface.uSector.xyz, fullWorld, relWorld);
}
)";

// The probe programs this suite renders.
struct ProbeProgram
{
    const char* Name = nullptr;
    const char* VertexSource = nullptr;
};

const ProbeProgram kPayloadProbe{"deformation_motion_probe", kProbeVertexSource};
const ProbeProgram kStaticSurfaceProbe{"deformation_motion_static_surface_probe",
                                           kStaticSurfaceVertexSource};

// What one probe draw binds: the motion block, the camera block (null when the
// program reads none) and the push constants.
struct ProbeInputs
{
    DeformationMotionParamsGPU Params{};
    const CameraData* Camera = nullptr;
    const void* Push = nullptr;
    uint32_t PushBytes = 0;
};

// Half-float decode for the R16G16B16A16_FLOAT readback.
float DecodeHalf(uint16_t bits)
{
    const uint32_t sign = static_cast<uint32_t>(bits >> 15) << 31;
    const uint32_t exponent = (bits >> 10) & 0x1Fu;
    const uint32_t mantissa = bits & 0x3FFu;
    uint32_t out = 0;
    if (exponent == 0)
    {
        if (mantissa == 0)
            out = sign;
        else
        {
            uint32_t e = 127 - 15 + 1;
            uint32_t m = mantissa;
            while ((m & 0x400u) == 0)
            {
                m <<= 1;
                --e;
            }
            m &= 0x3FFu;
            out = sign | (e << 23) | (m << 13);
        }
    }
    else if (exponent == 0x1Fu)
        out = sign | 0x7F800000u | (mantissa << 13);
    else
        out = sign | ((exponent - 15 + 127) << 23) | (mantissa << 13);
    float result = 0.0f;
    std::memcpy(&result, &out, sizeof(result));
    return result;
}

// The four channels of the R16G16B16A16_FLOAT readback texel at (x, y).
Mathematics::Vector4 DecodeTexel(const uint8_t* bytes, uint32_t x, uint32_t y)
{
    const size_t texel = (static_cast<size_t>(y) * kWidth + x) * 8u;
    Mathematics::Vector4 out{};
    for (size_t channel = 0; channel < 4; ++channel)
    {
        uint16_t half = 0;
        std::memcpy(&half, bytes + texel + channel * 2u, sizeof(half));
        out[channel] = DecodeHalf(half);
    }
    return out;
}

struct ProbeResult
{
    bool Ran = false;
    std::string SkipReason;
    // The payload at the probe pixel.
    Mathematics::Vector4 Motion{};
    // The delta (x, y) of every texel, row by row, and the smallest validity
    // channel of the target.
    std::vector<float> Deltas;
    float MinValidity = 0.0f;
};

// Compile the probe program's stages against the shipped include tree.
bool CompileProbeStages(const ProbeProgram& program, std::vector<uint8_t>& outVertex,
                        std::vector<uint8_t>& outFragment, std::string& outError)
{
    ShaderProgramCompileRequest req{};
    req.debugName = program.Name;
    const fs::path shaderRoot =
        fs::path(GE_RENDERER_REPO_ROOT) / "Engine" / "Modules" / "Rendering" / "Shaders";
    req.baseDirectory = shaderRoot / "Adapters";
    req.cacheRoot = fs::temp_directory_path() / "ge_motion_payload_probe_cache";
    req.includeDirs = {shaderRoot / "Includes"};

    ShaderStageCompileSpec vs{};
    vs.stage = "vs";
    vs.sourcePath = req.baseDirectory / (std::string(program.Name) + ".vert");
    vs.inlineSource = program.VertexSource;
    ShaderStageCompileSpec fs_{};
    fs_.stage = "fs";
    fs_.sourcePath = req.baseDirectory / (std::string(program.Name) + ".frag");
    fs_.inlineSource = kProbeFragmentSource;
    req.stages = {vs, fs_};

    ShaderProgramCompileResult result{};
    if (!ShaderCompileService::CompileProgramToCache(req, ShaderSourceKind::SpirV, result,
                                                    &outError))
        return false;
    const auto vsIt = result.stageBytes.find("vs");
    const auto fsIt = result.stageBytes.find("fs");
    if (vsIt == result.stageBytes.end() || fsIt == result.stageBytes.end())
    {
        outError = "probe program produced no stage bytes";
        return false;
    }
    outVertex = vsIt->second;
    outFragment = fsIt->second;
    return true;
}

// Render one frame of `program` with `inputs`, and read the payload back.
ProbeResult RenderProbe(const ProbeProgram& program, const ProbeInputs& inputs)
{
    ProbeResult out{};
#ifdef _WIN32
    _putenv_s("GE_HEADLESS_TEST", "1");
#else
    setenv("GE_HEADLESS_TEST", "1", 1);
#endif
    if (!ShaderCompileService::IsCompilerAvailable())
    {
        out.SkipReason = "no shader compiler in this build";
        return out;
    }

    std::vector<uint8_t> vertexSpv;
    std::vector<uint8_t> fragmentSpv;
    std::string error;
    if (!CompileProbeStages(program, vertexSpv, fragmentSpv, error))
    {
        out.SkipReason = "probe compile failed: " + error;
        return out;
    }

    IDevice* dev = SharedHeadlessDevice();
    if (!dev)
    {
        out.SkipReason = "no graphics device";
        return out;
    }

    ReflectionOptions ro{};
    StageReflectionResult rvs{};
    StageReflectionResult rfs{};
    if (!ReflectSpirv(ShaderStageKind::Vertex, reinterpret_cast<const uint32_t*>(vertexSpv.data()),
                      vertexSpv.size() / 4, ro, rvs, &error) ||
        !ReflectSpirv(ShaderStageKind::Fragment,
                      reinterpret_cast<const uint32_t*>(fragmentSpv.data()),
                      fragmentSpv.size() / 4, ro, rfs, &error))
    {
        out.SkipReason = "probe reflection failed: " + error;
        return out;
    }
    ShaderMeta meta = MergeStages({rvs, rfs});

    TextureDesc dstDesc{};
    dstDesc.width = kWidth;
    dstDesc.height = kHeight;
    dstDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    dstDesc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget) |
                    static_cast<uint32_t>(TextureUsage::TransferSrc);
    const TextureHandle dst = dev->CreateTexture(dstDesc);
    if (!dst.IsValid())
    {
        out.SkipReason = "render target creation failed";
        return out;
    }

    PipelineDesc pd{};
    pd.type = PipelineType::Graphics;
    pd.vertexShader = vertexSpv;
    pd.pixelShader = fragmentSpv;
    pd.debugName = "DeformationMotionPayloadProbe";
    MaterialBuilder::FormatsHint formats{};
    formats.ColorFormats = {static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT)};
    std::string buildError;
    if (!MaterialBuilder::BuildPipelineDescFromMeta(meta, pd, formats,
                                                    MaterialBuilder::MergeMode::Auto,
                                                    MaterialBuilder::PushConstantPolicy{},
                                                    &buildError))
    {
        out.SkipReason = "probe pipeline desc failed: " + buildError;
        return out;
    }
    const PipelineHandle pipe = dev->CreatePipeline(pd);
    if (pipe == INVALID_HANDLE)
    {
        out.SkipReason = "probe pipeline creation failed";
        return out;
    }

    // The block the fragment reads, and the never-read history the shipped
    // declaration carries beside it.
    BufferDesc paramsDesc{};
    paramsDesc.size = sizeof(DeformationMotionParamsGPU);
    paramsDesc.usage = static_cast<uint32_t>(BufferUsage::Uniform);
    paramsDesc.memoryUsage = BufferMemoryUsage::Upload;
    paramsDesc.debugName = "DeformationMotionPayloadProbe.Params";
    const BufferHandle paramsBuffer = dev->CreateBuffer(paramsDesc);
    BufferDesc historyDesc{};
    historyDesc.size = sizeof(uint32_t);
    historyDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    historyDesc.memoryUsage = BufferMemoryUsage::Upload;
    historyDesc.debugName = "DeformationMotionPayloadProbe.History";
    const BufferHandle historyBuffer = dev->CreateBuffer(historyDesc);
    if (!paramsBuffer.IsValid() || !historyBuffer.IsValid())
    {
        out.SkipReason = "probe buffer creation failed";
        return out;
    }
    if (void* mapped = dev->MapBuffer(paramsBuffer))
    {
        std::memcpy(mapped, &inputs.Params, sizeof(inputs.Params));
        dev->UnmapBuffer(paramsBuffer);
    }
    BufferHandle cameraBuffer{};
    if (inputs.Camera != nullptr)
    {
        BufferDesc cameraDesc{};
        cameraDesc.size = sizeof(CameraData);
        cameraDesc.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        cameraDesc.memoryUsage = BufferMemoryUsage::Upload;
        cameraDesc.debugName = "DeformationMotionPayloadProbe.Camera";
        cameraBuffer = dev->CreateBuffer(cameraDesc);
        if (!cameraBuffer.IsValid())
        {
            out.SkipReason = "probe camera buffer creation failed";
            return out;
        }
        if (void* mapped = dev->MapBuffer(cameraBuffer))
        {
            std::memcpy(mapped, inputs.Camera, sizeof(CameraData));
            dev->UnmapBuffer(cameraBuffer);
        }
    }
    if (void* mapped = dev->MapBuffer(historyBuffer))
    {
        const uint32_t continuous = 0x200u;
        std::memcpy(mapped, &continuous, sizeof(continuous));
        dev->UnmapBuffer(historyBuffer);
    }

    if (pd.descriptorSetLayouts.empty())
    {
        out.SkipReason = "probe pipeline reflected no descriptor set";
        return out;
    }
    DescriptorSetDesc dsDesc{};
    dsDesc.layout = pd.descriptorSetLayouts[0];
    dsDesc.transient = true;
    dsDesc.debugName = "DeformationMotionPayloadProbe.Set0";
    const DescriptorSetHandle ds = dev->CreateDescriptorSet(dsDesc);
    if (!ds.IsValid())
    {
        out.SkipReason = "probe descriptor set creation failed";
        return out;
    }
    dev->UpdateBufferBinding(ds, 45, paramsBuffer, 0, sizeof(DeformationMotionParamsGPU));
    dev->UpdateStorageBufferBinding(ds, 46, historyBuffer, 0, sizeof(uint32_t));
    if (cameraBuffer.IsValid())
        dev->UpdateBufferBinding(ds, 5, cameraBuffer, 0, sizeof(CameraData));

    auto cl = dev->CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(dst, ResourceState::Undefined,
                                                      ResourceState::RenderTarget));
    RenderPassDesc rp{};
    rp.colorTargets[0] = dst;
    rp.colorTargetCount = 1;
    rp.clearColor[0] = true;
    rp.colorStoreOp[0] = RenderPassDesc::StoreOp::Store;
    cl->BeginRenderPass(rp);
    cl->SetPipeline(pipe);
    cl->BindDescriptorSet(0, ds, pipe);
    // The same call the producer's pass makes: a top-left rect, flipped to the
    // Y-up viewport by the backend.
    cl->SetViewport(0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight));
    cl->SetScissor(0, 0, kWidth, kHeight);
    cl->SetConstants(0, 0, inputs.PushBytes, inputs.Push);
    cl->Draw(3, 1);
    cl->EndRenderPass();
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(dst, ResourceState::RenderTarget,
                                                      ResourceState::CopySource));
    const uint32_t readbackBytes = kWidth * kHeight * 8u;
    const BufferHandle readback = dev->CreateReadbackBuffer(readbackBytes);
    cl->CopyTextureToBuffer(dst, readback, kWidth, kHeight);
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    dev->ExecuteCommandLists(lists);
    dev->WaitForIdle();

    if (const auto* bytes = static_cast<const uint8_t*>(dev->MapBuffer(readback)))
    {
        out.Motion = DecodeTexel(bytes, kProbeX, kProbeY);
        out.MinValidity = 1.0f;
        out.Deltas.reserve(static_cast<size_t>(kWidth) * kHeight * 2u);
        for (uint32_t y = 0; y < kHeight; ++y)
        {
            for (uint32_t x = 0; x < kWidth; ++x)
            {
                const Mathematics::Vector4 texel = DecodeTexel(bytes, x, y);
                out.Deltas.push_back(texel.x);
                out.Deltas.push_back(texel.y);
                out.MinValidity = std::min(out.MinValidity, texel.w);
            }
        }
        dev->UnmapBuffer(readback);
        out.Ran = true;
    }
    else
        out.SkipReason = "readback mapping failed";

    if (cameraBuffer.IsValid())
        dev->DestroyBuffer(cameraBuffer);
    dev->DestroyBuffer(readback);
    dev->DestroyBuffer(historyBuffer);
    dev->DestroyBuffer(paramsBuffer);
    dev->DestroyTexture(dst);
    return out;
}

// One arm of the convention: a point whose JITTERED projection lands on the
// probe pixel's centre, and a previous endpoint for it.
struct ConventionArm
{
    DeformationMotionParamsGPU Params{};
    float PrevClip[4]{};
    Vec2 ExpectedDelta{};
};

ConventionArm BuildArm(float jitterTexelsX, float jitterTexelsY)
{
    ConventionArm arm{};

    // The frozen NDC offsets the view would carry for this jitter, through the
    // production conversion (ViewRegistry::ResolveJitteredCameraData).
    const float ndcJitterX = 2.0f * jitterTexelsX / static_cast<float>(kWidth);
    const float ndcJitterY = 2.0f * jitterTexelsY / static_cast<float>(kHeight);

    // The probe pixel's centre IS the jittered raster position of the point
    // under test, by construction.
    const Vec2 jitteredUv{(static_cast<float>(kProbeX) + 0.5f) / static_cast<float>(kWidth),
                          (static_cast<float>(kProbeY) + 0.5f) / static_cast<float>(kHeight)};
    const Vec2 jitteredNdc = ViewportUVToYUpNdc(jitteredUv);
    // ApplyNdcJitter ADDS the offset in Y-up normalized device coordinates, so
    // the unjittered projection of the same point is the offset taken back off.
    const Vec2 currentNdc{jitteredNdc.X - ndcJitterX, jitteredNdc.Y - ndcJitterY};
    const Vec2 currentUv = YUpNdcToViewportUV(currentNdc);

    // A previous endpoint elsewhere in the viewport: the vertex moved.
    const Vec2 previousUv{0.28f, 0.66f};
    const Vec2 previousNdc = ViewportUVToYUpNdc(previousUv);
    // Carried through a non-unit w so the payload's perspective divide runs.
    const float previousW = 2.5f;
    arm.PrevClip[0] = previousNdc.X * previousW;
    arm.PrevClip[1] = previousNdc.Y * previousW;
    arm.PrevClip[2] = 0.25f * previousW;
    arm.PrevClip[3] = previousW;

    arm.ExpectedDelta = {currentUv.X - previousUv.X, currentUv.Y - previousUv.Y};

    // The block, through the production builder: the same call the producer's
    // pass makes, with the same argument shapes.
    ViewTemporalSample previous{};
    previous.DeformationOrigin = 0.0;
    SetCameraEye(previous.Camera, Mathematics::WorldPosition{});
    ViewTemporalSample current{};
    SetCameraEye(current.Camera, Mathematics::WorldPosition{});
    DeformationMotionEndpoint endpoint{};
    endpoint.Previous = &previous;
    endpoint.PreviousValid = true;
    endpoint.Current = &current;
    DeformationMotionRaster raster{};
    raster.Viewport = Mathematics::Rect{0.0f, 0.0f, static_cast<float>(kWidth),
                                        static_cast<float>(kHeight)};
    raster.NdcJitterX = ndcJitterX;
    raster.NdcJitterY = ndcJitterY;
    BuildDeformationMotionParams(endpoint, raster, arm.Params);
    return arm;
}

// Half-float storage of a delta of this magnitude resolves to about 5e-4; the
// tolerance is that, not a fitted number. A flipped jitter sign moves the
// result by 2 * jitter / extent, which is 1.2e-2 on x and 1.3e-2 on y here —
// more than twenty times the tolerance, which is what makes the arm
// falsifiable rather than merely green.
constexpr float kHalfFloatTolerance = 1.0e-3f;

ProbeResult RenderConventionArm(const ConventionArm& arm)
{
    ProbeInputs inputs{};
    inputs.Params = arm.Params;
    inputs.Push = arm.PrevClip;
    inputs.PushBytes = sizeof(arm.PrevClip);
    return RenderProbe(kPayloadProbe, inputs);
}

// The static surface probe's camera and surface. The surface is a plane that
// faces the eye at kSurfaceDistance and covers the whole target.
constexpr float kSurfaceFovY = 1.0472f;
constexpr float kSurfaceNear = 0.1f;
constexpr float kSurfaceFar = 1000.0f;
constexpr double kSurfaceDistance = 20.0;
// The oracle is the same view near the origin: the far eye and surface hold the
// near offsets inside sector 293 (300 km on x and z), so the camera-relative
// raster and every texel's payload are the same.
constexpr double kFarSectorOffset = 293.0 * Mathematics::kWorldSectorSize;
// The rasterizer snaps each vertex to a 1/256 px grid, so the near arm's previous
// endpoint and gl_FragCoord can differ by that step: 1.2e-4 of this 32 px tall
// target.
constexpr float kSubPixelStepUv = 1.0f / (256.0f * static_cast<float>(kHeight));
// Two arms that raster the same geometry write the same payload, within the
// last-bit rounding of their matrices. 1e-6 of the viewport is 0.003 px at
// 3067 px wide.
constexpr float kSameRasterTolerance = 1.0e-6f;

// The previous endpoint's push block of the static surface probe.
struct SurfacePush
{
    float Corners[3][4]{};
    int32_t Sector[4]{};
};
static_assert(sizeof(SurfacePush) == 64, "SurfacePush mirrors the probe's push-constant block");

// A camera at `eye` that looks along +Z, built as an editor builds it: the
// double eye through SetCameraEye.
CameraData CameraLookingAlongZ(const WorldPosition& eye)
{
    const Vector3 eyeF = eye - WorldPosition{};
    CameraData camera{};
    camera.view = Mathematics::MakeLookAtLH(eyeF, eyeF + Vector3{0.0f, 0.0f, 1.0f},
                                            Vector3{0.0f, 1.0f, 0.0f});
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(
        kSurfaceFovY, static_cast<float>(kWidth) / static_cast<float>(kHeight), kSurfaceNear,
        kSurfaceFar);
    camera.viewProj = camera.proj * camera.view;
    SetCameraEye(camera, eye);
    return camera;
}

// A triangle in the plane z = eye.z + kSurfaceDistance that covers the view
// of a camera at `eye`, stored local to the sector of `eye`.
SurfacePush SurfaceFacing(const WorldPosition& eye)
{
    const Mathematics::Vector2 kCorners[3] = {{-100.0f, -100.0f}, {300.0f, -100.0f}, {-100.0f, 300.0f}};
    Vector3Int sector;
    Vector3 eyeLocal;
    eye.ToSector(sector, eyeLocal);
    const WorldPosition sectorOrigin = WorldPosition::FromSector(sector, Vector3{});
    SurfacePush push{};
    for (int corner = 0; corner < 3; ++corner)
    {
        const WorldPosition world{eye.X + kCorners[corner].x, eye.Y + kCorners[corner].y,
                                  eye.Z + kSurfaceDistance};
        const Vector3 local = world - sectorOrigin;
        push.Corners[corner][0] = local.x;
        push.Corners[corner][1] = local.y;
        push.Corners[corner][2] = local.z;
        push.Corners[corner][3] = 1.0f;
    }
    push.Sector[0] = sector.x;
    push.Sector[1] = sector.y;
    push.Sector[2] = sector.z;
    return push;
}

// Render the static surface facing `currentEye` as the motion variant draws
// it, with the previous frame seen from `previousEye`.
ProbeResult RenderStaticSurface(const WorldPosition& previousEye, const WorldPosition& currentEye)
{
    ViewTemporalSample previous{};
    previous.Camera = CameraLookingAlongZ(previousEye);
    ViewTemporalSample current{};
    current.Camera = CameraLookingAlongZ(currentEye);
    DeformationMotionEndpoint endpoint{};
    endpoint.Previous = &previous;
    endpoint.PreviousValid = true;
    endpoint.Current = &current;
    DeformationMotionRaster raster{};
    raster.Viewport = Mathematics::Rect{0.0f, 0.0f, static_cast<float>(kWidth),
                                        static_cast<float>(kHeight)};
    raster.RenderOriginSector = GameEngine::Engine::Renderer::CameraRenderOriginSector(current.Camera);

    const SurfacePush push = SurfaceFacing(currentEye);
    ProbeInputs inputs{};
    // A refusal of this pair is a failure of the builder, not a missing device.
    if (!BuildDeformationMotionParams(endpoint, raster, inputs.Params))
    {
        ADD_FAILURE() << "the production builder refused a valid endpoint pair";
        ProbeResult refused{};
        refused.SkipReason = "the production builder refused a valid endpoint pair";
        return refused;
    }
    inputs.Camera = &current.Camera;
    inputs.Push = &push;
    inputs.PushBytes = sizeof(push);
    return RenderProbe(kStaticSurfaceProbe, inputs);
}

WorldPosition MovedFarFromTheOrigin(const WorldPosition& nearPosition)
{
    return WorldPosition{nearPosition.X + kFarSectorOffset, nearPosition.Y,
                         nearPosition.Z + kFarSectorOffset};
}

float MaxAbsDelta(const ProbeResult& result, size_t axis)
{
    float largest = 0.0f;
    for (size_t i = axis; i < result.Deltas.size(); i += 2)
        largest = std::max(largest, std::fabs(result.Deltas[i]));
    return largest;
}

// The largest per-texel difference of two arms' deltas, on either axis.
float MaxDeltaDifference(const ProbeResult& a, const ProbeResult& b)
{
    float largest = 0.0f;
    for (size_t i = 0; i < a.Deltas.size() && i < b.Deltas.size(); ++i)
        largest = std::max(largest, std::fabs(a.Deltas[i] - b.Deltas[i]));
    return largest;
}

} // namespace

TEST(DeformationMotionPayload, JitterIsTakenBackOffInBothSigns)
{
    for (const int sign : {1, -1})
    {
        const ConventionArm arm =
            BuildArm(static_cast<float>(sign) * kJitterTexelsX,
                     static_cast<float>(sign) * kJitterTexelsY);
        const ProbeResult result = RenderConventionArm(arm);
        if (!result.Ran)
            GTEST_SKIP() << result.SkipReason;

        SCOPED_TRACE(sign > 0 ? "positive jitter" : "negated jitter");
        EXPECT_NEAR(result.Motion[0], arm.ExpectedDelta.X, kHalfFloatTolerance);
        EXPECT_NEAR(result.Motion[1], arm.ExpectedDelta.Y, kHalfFloatTolerance);
        // The third channel is the previous endpoint's normalized depth and the
        // fourth is validity: a written texel says an exact vector exists here.
        EXPECT_NEAR(result.Motion[2], 0.25f, kHalfFloatTolerance);
        EXPECT_NEAR(result.Motion[3], 1.0f, kHalfFloatTolerance);
    }
}

TEST(DeformationMotionPayload, APreviousEndpointBehindTheEyeExportsTheSentinel)
{
    ConventionArm arm = BuildArm(kJitterTexelsX, kJitterTexelsY);
    // A vertex behind the eye of its own frame has no usable previous surface.
    // This is the encoding the producer uses for a discontinuous instance too,
    // so the row gates both.
    arm.PrevClip[3] = 0.0f;
    const ProbeResult result = RenderConventionArm(arm);
    if (!result.Ran)
        GTEST_SKIP() << result.SkipReason;

    EXPECT_NEAR(result.Motion[0], 100.0f, 0.5f);
    EXPECT_NEAR(result.Motion[1], 100.0f, 0.5f);
    EXPECT_NEAR(result.Motion[3], 0.0f, kHalfFloatTolerance);
}

// A static surface writes the same motion at any distance from the origin: both
// endpoints are projected relative to the render origin.
TEST(DeformationMotionPayload, AStaticSurfaceFarFromTheOriginWritesWhatItWritesNearTheOrigin)
{
    const WorldPosition nearEye{-28.63, 7.21, -46.19};
    const ProbeResult nearArm = RenderStaticSurface(nearEye, nearEye);
    if (!nearArm.Ran)
        GTEST_SKIP() << nearArm.SkipReason;
    const WorldPosition farEye = MovedFarFromTheOrigin(nearEye);
    const ProbeResult farArm = RenderStaticSurface(farEye, farEye);
    if (!farArm.Ran)
        GTEST_SKIP() << farArm.SkipReason;

    EXPECT_LE(MaxAbsDelta(nearArm, 0), kSubPixelStepUv) << "a static surface near the origin did not move";
    EXPECT_LE(MaxAbsDelta(nearArm, 1), kSubPixelStepUv) << "a static surface near the origin did not move";
    EXPECT_LE(MaxDeltaDifference(farArm, nearArm), kSameRasterTolerance)
        << "300 km out, the largest delta is " << MaxAbsDelta(farArm, 0) << " on x and "
        << MaxAbsDelta(farArm, 1) << " on y";
    EXPECT_NEAR(farArm.MinValidity, 1.0f, kHalfFloatTolerance) << "every texel carries an exact vector";
}

// The eye steps 0.5 m along x across a sector edge (0/1 near the origin, 293/294
// 300 km out), so the previous render origin differs. A plane that faces the eye
// shifts on the whole viewport by -P00 * step / distance in NDC, half that in UV.
TEST(DeformationMotionPayload, AnEyeThatCrossesASectorEdgeFarFromTheOriginMeasuresOnlyItsOwnStep)
{
    // Sector s holds [s - 0.5, s + 0.5) sectors of x, so the 0/1 edge is at 512 m.
    constexpr double kSectorEdgeX = 0.5 * Mathematics::kWorldSectorSize;
    constexpr double kStep = 0.5;
    const WorldPosition nearPrevious{kSectorEdgeX - 0.5 * kStep, 7.21, -46.19};
    const WorldPosition nearCurrent{kSectorEdgeX + 0.5 * kStep, 7.21, -46.19};
    const ProbeResult nearArm = RenderStaticSurface(nearPrevious, nearCurrent);
    if (!nearArm.Ran)
        GTEST_SKIP() << nearArm.SkipReason;
    const ProbeResult farArm =
        RenderStaticSurface(MovedFarFromTheOrigin(nearPrevious), MovedFarFromTheOrigin(nearCurrent));
    if (!farArm.Ran)
        GTEST_SKIP() << farArm.SkipReason;

    const double p00 = 1.0 / std::tan(0.5 * static_cast<double>(kSurfaceFovY)) /
                       (static_cast<double>(kWidth) / static_cast<double>(kHeight));
    const float expectedDeltaX = static_cast<float>(-0.5 * p00 * kStep / kSurfaceDistance);
    EXPECT_NEAR(nearArm.Motion[0], expectedDeltaX, kSubPixelStepUv) << "the step near the origin";
    EXPECT_LE(MaxAbsDelta(nearArm, 1), kSubPixelStepUv) << "the step is along x only";
    EXPECT_LE(MaxDeltaDifference(farArm, nearArm), kSameRasterTolerance)
        << "300 km out, the delta at the probe pixel is " << farArm.Motion[0] << " on x against "
        << nearArm.Motion[0] << " near the origin";
    EXPECT_NEAR(farArm.MinValidity, 1.0f, kHalfFloatTolerance) << "every texel carries an exact vector";
}
