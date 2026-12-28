// A surface fogged in its own shader takes the same fog as the passes that fog the resolved scene
// give a pixel showing a surface at the same distance along the same direction. Both sides run as they
// ship. For the height fog: height_fog_pixel_probe.frag, which evaluates height_fog_pixel.glsl (the
// cloud composites and the fog glow) over a 1x1 scene whose depth puts the surface there, against
// forward_fog_probe*.frag, which evaluate forward_fog.glsl (the forward adapter's fog) for a surface at
// that place. For the volumetric fog: volumetric_fog_composite.frag over a surface at the same
// distance, reading a froxel volume this file fills, against volumetric_fog_forward_probe*.frag. The
// composite filters the volume over five screen taps, each at the depth under it, and the forward fog
// reads one trilinear tap at the surface's own distance: the composite's surface is one at the same
// distance under every tap, each tap's depth texel putting it there along its own ray. The CPU places
// the camera, writes the parameter blocks and the volume, composites the volumetric fog's output by
// its blend (scene * transmittance + in-scatter) and compares the pixels; it evaluates no fog.
//
// The blend weights are pinned against the same draws: an additive surface takes the scene's fog less
// its in-scatter, and a premultiplied one of alpha a takes it less (1 - a) of the in-scatter.
//
// Skips only without a Vulkan device; a missing shader fails.
#include <gtest/gtest.h>

#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"
#include "Engine/Rendering/CameraUtils.h"
#include "Engine/Rendering/ExposureReadbackFeature.h"
#include "Engine/Rendering/HeightFogParamsUBO.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/ViewParamsLayout.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "Rendering/Utils/TextureUploadHelpers.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <numbers>
#include <stdexcept>
#include <string>
#include <vector>

using namespace GameEngine::Rendering;
using GameEngine::Engine::Renderer::HeightFogColorSource;
using GameEngine::Engine::Renderer::HeightFogFlagDistanceEnabled;
using GameEngine::Engine::Renderer::HeightFogFlagHeightEnabled;
using GameEngine::Engine::Renderer::HeightFogFlagNoiseEnabled;
using GameEngine::Engine::Renderer::HeightFogParamsUBO;

namespace
{
// One RGBA32F texel as the probes upload and read it back.
using Pixel = std::array<float, 4>;
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Vector3;

void Require(bool condition, const std::string& why)
{
    if (!condition)
        throw std::runtime_error(why);
}

// Where the camera stands and looks: yaw about +Y, then pitch (positive looks up), looking down
// view -Z.
struct Pose
{
    Vector3 Camera{};
    float YawDeg = 0, PitchDeg = 0;
    float Distance = 0;
};

constexpr float kNear = 0.5f;
constexpr float kFar = 20000.0f;

// The view's rotation, world from view: Ry(yaw) * Rx(pitch). Column c is the view's axis c in world space.
Matrix4x4 WorldFromViewRotation(const Pose& pose)
{
    const float y = pose.YawDeg * std::numbers::pi_v<float> / 180.0f;
    const float p = pose.PitchDeg * std::numbers::pi_v<float> / 180.0f;
    const float cy = std::cos(y), sy = std::sin(y), cp = std::cos(p), sp = std::sin(p);
    Matrix4x4 r = Matrix4x4::Identity();
    r[0] = glm::vec4(cy, 0.0f, -sy, 0.0f);
    r[1] = glm::vec4(sy * sp, cp, cy * sp, 0.0f);
    r[2] = glm::vec4(sy * cp, -sp, cy * cp, 0.0f);
    return r;
}

// The fragment's place: the camera plus Distance along view -Z.
Vector3 Target(const Pose& pose)
{
    const Matrix4x4 r = WorldFromViewRotation(pose);
    return pose.Camera - Vector3(r[2].x, r[2].y, r[2].z) * pose.Distance;
}

// A 1x1 view looking at the target through its centre. The projection is an infinite reversed-Z
// perspective, so the surface Distance ahead has depth kNear / Distance; the sky is depth 0.
ViewParamsUBO View(const Pose& pose)
{
    ViewParamsUBO v{};
    // invView = [R | camera]; view = [R^T | -R^T * camera].
    Matrix4x4 invView = WorldFromViewRotation(pose);
    invView[3] = glm::vec4(pose.Camera.x, pose.Camera.y, pose.Camera.z, 1.0f);
    Matrix4x4 view = Matrix4x4::Identity();
    for (int column = 0; column < 3; ++column)
        for (int row = 0; row < 3; ++row)
            view[column][row] = invView[row][column];
    for (int row = 0; row < 3; ++row)
        view[3][row] = -(invView[row].x * pose.Camera.x + invView[row].y * pose.Camera.y +
                         invView[row].z * pose.Camera.z);
    std::memcpy(v.ge_viewRel, view.Data(), sizeof(v.ge_viewRel));
    std::memcpy(v.ge_invViewRel, invView.Data(), sizeof(v.ge_invViewRel));
    // P rows: [s 0 0 0], [0 s 0 0], [0 0 0 n], [0 0 -1 0]; its inverse rows:
    // [1/s 0 0 0], [0 1/s 0 0], [0 0 0 -1], [0 0 1/n 0].
    const float s = 1.0f;
    Matrix4x4 proj(glm::mat4(0.0f));
    proj[0][0] = s;
    proj[1][1] = s;
    proj[3][2] = kNear;
    proj[2][3] = -1.0f;
    Matrix4x4 invProj(glm::mat4(0.0f));
    invProj[0][0] = 1.0f / s;
    invProj[1][1] = 1.0f / s;
    invProj[3][2] = -1.0f;
    invProj[2][3] = 1.0f / kNear;
    std::memcpy(v.ge_proj, proj.Data(), sizeof(v.ge_proj));
    std::memcpy(v.ge_invProj, invProj.Data(), sizeof(v.ge_invProj));
    const auto depthTerms = GameEngine::Engine::Renderer::ProjectionDepthTerms::Of(proj);
    v.ge_depthTerms[0] = depthTerms.M22;
    v.ge_depthTerms[1] = depthTerms.M32;
    v.ge_depthTerms[2] = depthTerms.M23;
    v.ge_depthTerms[3] = depthTerms.M33;
    v.ge_viewRanges[0] = kNear;
    v.ge_viewRanges[1] = kFar;
    // The view is in sector (0,0,0): the relative frame holds the world values.
    v.ge_cameraPosRel[0] = pose.Camera.x;
    v.ge_cameraPosRel[1] = pose.Camera.y;
    v.ge_cameraPosRel[2] = pose.Camera.z;
    v.ge_cameraPosRel[3] = 1;
    v.ge_renderOrigin[3] = 1024.0f;
    for (float& f : v.ge_screenSize)
        f = 1.0f;
    return v;
}

// The volumetric fog's parameter block (volumetric_fog_params_fields.glsl, std140).
struct VolumetricFogParams
{
    float invViewProj[16];
    float view[16];
    float cameraPos[4];
    float sunDirection[4];
    float sunColor[4];
    float ambientColor[4];
    float albedoDensity[4];
    float emissionAnisotropy[4];
    float heightParams[4];
    float noiseParams[4];
    float noiseVelocityTime[4];
    float noiseChannelWeights[4];
    float densityParams[4];
    float volumeParams[4];
    float gridParams[4];
    float jitterParams[4];
    float fogExtraParams[4];
    float prevViewProj[16];
    float prevCameraPos[4];
    float noiseOriginPhase[4];
    float iblUp[4];
};
static_assert(sizeof(VolumetricFogParams) == 480, "VolumetricFogParams must match volumetric_fog_params_fields.glsl");

constexpr uint32_t kGridW = 8, kGridH = 6, kGridSlices = 16;
// The depth the composite reads its taps from: fine enough that its five taps fall in five texels.
constexpr uint32_t kSphereDepthSize = 64;

// A global fog reaching 800 units, with slices spread by the square, whose light past the volume
// continues analytically (heightParams.w), plus the parameters only the view writes.
VolumetricFogParams BaseVolumetricFog(const Pose& pose)
{
    VolumetricFogParams f{};
    const ViewParamsUBO v = View(pose);
    const Matrix4x4 viewProj = Matrix4x4::FromColumnMajor(v.ge_proj) * Matrix4x4::FromColumnMajor(v.ge_viewRel);
    const Matrix4x4 invViewProj = GameEngine::Mathematics::Inverse(viewProj);
    std::memcpy(f.invViewProj, invViewProj.Data(), sizeof(f.invViewProj));
    std::memcpy(f.view, v.ge_viewRel, sizeof(f.view));
    f.cameraPos[0] = pose.Camera.x;
    f.cameraPos[1] = pose.Camera.y;
    f.cameraPos[2] = pose.Camera.z;
    f.cameraPos[3] = 1;
    const Vector3 sun(0.3f, 0.8f, -0.52f);
    f.sunDirection[0] = sun.x;
    f.sunDirection[1] = sun.y;
    f.sunDirection[2] = sun.z;
    f.sunColor[0] = 2.0f;
    f.sunColor[1] = 1.8f;
    f.sunColor[2] = 1.5f;
    f.ambientColor[0] = 0.4f;
    f.ambientColor[1] = 0.45f;
    f.ambientColor[2] = 0.55f;
    f.albedoDensity[0] = 0.8f;
    f.albedoDensity[1] = 0.82f;
    f.albedoDensity[2] = 0.86f;
    f.albedoDensity[3] = 0.0015f;
    f.emissionAnisotropy[0] = 0.01f;
    f.emissionAnisotropy[1] = 0.012f;
    f.emissionAnisotropy[2] = 0.015f;
    f.emissionAnisotropy[3] = 0.35f;
    f.heightParams[0] = 0.0f;   // base height
    f.heightParams[1] = 220.0f; // falloff
    f.heightParams[3] = 1.0f;   // global: continues past the volume
    f.volumeParams[0] = 800.0f;
    f.volumeParams[1] = 2.0f;
    f.gridParams[0] = float(kGridW);
    f.gridParams[1] = float(kGridH);
    f.gridParams[2] = float(kGridSlices);
    f.fogExtraParams[0] = 0.75f; // composite depth bias
    f.fogExtraParams[2] = 0.15f; // sky fade
    f.iblUp[1] = 1.0f;           // the irradiance cube's sky along +Y, as on a flat planet
    return f;
}

HeightFogParamsUBO BaseFog()
{
    HeightFogParamsUBO f{};
    f.intensity = 1.0f;
    f.density = 0.6f;
    f.minDistance = 30.0f;
    f.smoothLength = 200.0f;
    f.baseHeight = 0.0f;
    f.transitionLength = 150.0f;
    f.maxDistance = 3000.0f;
    f.maxOpacity = 0.95f;
    f.sunIntensity = 1.5f;
    f.flags = HeightFogFlagDistanceEnabled | HeightFogFlagHeightEnabled;
    return f;
}

struct Image
{
    TextureHandle Handle{};
    uint32_t Width = 0, Height = 0;
};

struct Pipeline
{
    PipelineHandle Handle{};
    PipelineDesc Desc{};
    ShaderMeta Meta{};
};

class FogForwardParity : public ::testing::Test
{
  protected:
    void SetUp() override
    {
#ifdef _WIN32
        _putenv_s("GE_HEADLESS_TEST", "1");
#else
        setenv("GE_HEADLESS_TEST", "1", 1);
#endif
        Utils::SetShaderPathResolver(+[](const std::filesystem::path& rel)
                                     { return std::filesystem::path(RENDERING_SHADER_OUTPUT_DIR) / rel; });
        DeviceDesc dd{};
        dd.preferredAPI = GraphicsAPI::Vulkan;
        dd.enableDynamicRendering = true;
        m_Device = DeviceFactory::CreateDevice(dd);
        if (!m_Device || !m_Device->Initialize(dd))
            GTEST_SKIP() << "No usable Vulkan device";
        m_Sampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("HeightFogParity"));
        ASSERT_TRUE(m_Sampler.IsValid());
        BufferDesc bd{};
        bd.size = sizeof(ViewParamsUBO);
        bd.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        bd.memoryUsage = BufferMemoryUsage::Upload;
        m_ViewBuffer = m_Device->CreateBuffer(bd);
        bd.size = sizeof(HeightFogParamsUBO);
        m_FogBuffer = m_Device->CreateBuffer(bd);
        bd.size = sizeof(VolumetricFogParams);
        m_VolumetricBuffer = m_Device->CreateBuffer(bd);
        // The view's ExposureHistory, as the pipeline binds it: scene colour stored at pre-exposure 1.
        bd.size = GameEngine::Engine::Renderer::ExposureReadbackFeature::kStateBytes;
        bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
        m_ExposureBuffer = m_Device->CreateBuffer(bd);
        ASSERT_TRUE(m_ViewBuffer.IsValid() && m_FogBuffer.IsValid() && m_VolumetricBuffer.IsValid() &&
                    m_ExposureBuffer.IsValid());
        GameEngine::Engine::Renderer::ExposureReadbackFeature::State exposure{};
        exposure.Scale = 1.0f;
        exposure.Valid = 1u;
        exposure.PreExposure = 1.0f;
        exposure.PreviousPreExposure = 1.0f;
        m_Device->UpdateBuffer(m_ExposureBuffer, 0, sizeof(exposure), &exposure);
        // A backdrop that changes with direction, for the sky colour sources.
        std::vector<Pixel> backdrop(64 * 32);
        for (uint32_t y = 0; y < 32; ++y)
            for (uint32_t x = 0; x < 64; ++x)
                backdrop[y * 64 + x] = {0.2f + 0.6f * x / 63.0f, 0.3f + 0.5f * y / 31.0f, 0.9f - 0.4f * x / 63.0f, 1};
        m_Backdrop = Upload(64, 32, backdrop);
        m_Depth = Allocate(1, 1);
        m_Scene = Allocate(1, 1);
        m_Volume = UploadVolume();
        m_SphereDepth = Allocate(kSphereDepthSize, kSphereDepthSize);
        m_Cube = UploadCube();
    }

    // A froxel volume whose in-scatter grows and transmittance falls with the slice, and which
    // changes across the screen too, so both the slice a distance picks and the composite's
    // screen-space taps show.
    Image UploadVolume()
    {
        std::vector<Pixel> voxels(size_t(kGridW) * kGridH * kGridSlices);
        for (uint32_t z = 0; z < kGridSlices; ++z)
            for (uint32_t y = 0; y < kGridH; ++y)
                for (uint32_t x = 0; x < kGridW; ++x)
                {
                    const float depth = (z + 0.5f) / kGridSlices;
                    const float across = (x + 0.5f) / kGridW, down = (y + 0.5f) / kGridH;
                    voxels[(size_t(z) * kGridH + y) * kGridW + x] = {
                        0.5f * depth + 0.2f * across, 0.45f * depth + 0.15f * down, 0.6f * depth * (0.7f + 0.3f * across),
                        std::exp(-2.2f * depth) * (0.9f + 0.1f * down)};
                }
        TextureDesc td{};
        td.width = kGridW;
        td.height = kGridH;
        td.depth = kGridSlices;
        td.mipLevels = td.arrayLayers = td.sampleCount = 1;
        td.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        td.debugName = "FogParity.Volume";
        Image image{m_Device->CreateTexture(td), kGridW, kGridH};
        Require(image.Handle.IsValid(), "volume allocation failed");
        GameEngine::Rendering::UploadTexture3D(m_Device.get(), image.Handle, voxels.data(), kGridW, kGridH, kGridSlices, kGridW * sizeof(Pixel));
        m_Images.push_back(image);
        return image;
    }

    // The irradiance cube the fog past the volume reads when the view has IBL: a different colour
    // on every face.
    Image UploadCube()
    {
        TextureDesc td{};
        td.width = td.height = 1;
        td.depth = 1;
        td.mipLevels = td.sampleCount = 1;
        td.arrayLayers = 6;
        td.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
        td.flags = TextureCreateFlags::CubeCompatible;
        td.debugName = "FogParity.Irradiance";
        Image cube{m_Device->CreateTexture(td), 1, 1};
        Require(cube.Handle.IsValid(), "cube allocation failed");
        const std::array<Pixel, 6> faces{{{0.9f, 0.8f, 0.7f, 1}, {0.3f, 0.35f, 0.4f, 1}, {1.2f, 1.25f, 1.4f, 1},
                                          {0.2f, 0.18f, 0.15f, 1}, {0.6f, 0.65f, 0.7f, 1}, {0.5f, 0.55f, 0.62f, 1}}};
        auto upload = m_Device->CreateUploadBuffer(sizeof(faces), "FogParity.CubeUpload");
        Require(upload.IsValid(), "upload allocation failed");
        m_Device->UpdateBuffer(upload, 0, sizeof(faces), faces.data());
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(cube.Handle, ResourceState::Undefined, ResourceState::CopyDest,
                                                          0, 1, 0, 6));
        for (uint32_t face = 0; face < 6; ++face)
            cl->CopyBufferToTextureSubresource(upload, cube.Handle, 0, face, 1, 1, face * sizeof(Pixel), sizeof(Pixel));
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(cube.Handle, ResourceState::CopyDest,
                                                          ResourceState::ShaderResource, 0, 1, 0, 6));
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyBuffer(upload);
        m_Images.push_back(cube);
        return cube;
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        for (auto image : m_Images)
            m_Device->DestroyTexture(image.Handle);
        for (auto& [name, pipeline] : m_Pipelines)
            m_Device->DestroyPipeline(pipeline.Handle);
        if (m_Sampler.IsValid())
            m_Device->DestroySampler(m_Sampler);
        if (m_ViewBuffer.IsValid())
            m_Device->DestroyBuffer(m_ViewBuffer);
        if (m_FogBuffer.IsValid())
            m_Device->DestroyBuffer(m_FogBuffer);
        if (m_VolumetricBuffer.IsValid())
            m_Device->DestroyBuffer(m_VolumetricBuffer);
        if (m_ExposureBuffer.IsValid())
            m_Device->DestroyBuffer(m_ExposureBuffer);
        m_Device->Shutdown();
    }

    Image Allocate(uint32_t w, uint32_t h)
    {
        TextureDesc td{};
        td.width = w;
        td.height = h;
        td.depth = 1;
        td.mipLevels = td.arrayLayers = td.sampleCount = 1;
        td.format = static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT);
        td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::RenderTarget |
                                         TextureUsage::TransferSrc | TextureUsage::TransferDst);
        td.debugName = "HeightFogParity.Image";
        Image image{m_Device->CreateTexture(td), w, h};
        Require(image.Handle.IsValid(), "image allocation failed");
        m_Images.push_back(image);
        return image;
    }

    void Write(Image image, const std::vector<Pixel>& pixels)
    {
        auto upload = m_Device->CreateUploadBuffer(pixels.size() * sizeof(Pixel), "HeightFogParity.Upload");
        Require(upload.IsValid(), "upload allocation failed");
        m_Device->UpdateBuffer(upload, 0, pixels.size() * sizeof(Pixel), pixels.data());
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(image.Handle, ResourceState::Undefined, ResourceState::CopyDest));
        cl->CopyBufferToTextureSubresource(upload, image.Handle, 0, 0, image.Width, image.Height, 0,
                                          image.Width * sizeof(Pixel));
        cl->Barrier(
            ResourceBarrier::CreateTextureBarrier(image.Handle, ResourceState::CopyDest, ResourceState::ShaderResource));
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        m_Device->DestroyBuffer(upload);
    }

    Image Upload(uint32_t w, uint32_t h, const std::vector<Pixel>& pixels)
    {
        auto image = Allocate(w, h);
        Write(image, pixels);
        return image;
    }

    Pipeline& GetPipeline(const std::string& shader)
    {
        auto [it, added] = m_Pipelines.try_emplace(shader);
        if (!added)
            return it->second;
        auto& p = it->second;
        auto vs = Utils::LoadShaderFile("fullscreen_noinput.vert.spv");
        auto fs = Utils::LoadShaderFile((shader + ".frag.spv").c_str());
        Require(!vs.empty() && !fs.empty(), "missing shader: " + shader);
        StageReflectionResult rvs{}, rfs{};
        ReflectionOptions opts{};
        Require(ReflectSpirv(ShaderStageKind::Vertex, reinterpret_cast<const uint32_t*>(vs.data()), vs.size() / 4,
                             opts, rvs, nullptr),
                "vertex reflection failed");
        Require(ReflectSpirv(ShaderStageKind::Fragment, reinterpret_cast<const uint32_t*>(fs.data()), fs.size() / 4,
                             opts, rfs, nullptr),
                "fragment reflection failed: " + shader);
        p.Meta = MergeStages({rvs, rfs});
        p.Desc.type = PipelineType::Graphics;
        p.Desc.vertexShader = vs;
        p.Desc.pixelShader = fs;
        MaterialBuilder::FormatsHint formats{};
        formats.ColorFormats = {static_cast<uint32_t>(TextureFormat::R32G32B32A32_FLOAT)};
        std::string why;
        Require(MaterialBuilder::BuildPipelineDescFromMeta(p.Meta, p.Desc, formats, MaterialBuilder::MergeMode::Auto,
                                                           MaterialBuilder::PushConstantPolicy{}, &why),
                why);
        p.Handle = m_Device->CreatePipeline(p.Desc);
        Require(p.Handle.IsValid(), "pipeline creation failed: " + shader);
        return p;
    }

    // One fullscreen draw of `shader` into a 1x1 target, its set 0 bound by name.
    Pixel Draw(const std::string& shader, const std::vector<uint8_t>& pushConstants = {})
    {
        auto& p = GetPipeline(shader);
        Require(p.Meta.Sets.size() == 1 && p.Meta.Sets[0].Set == 0, "unexpected descriptor sets in " + shader);
        DescriptorSetDesc sd{};
        sd.layout = p.Desc.descriptorSetLayouts[0];
        sd.transient = false;
        auto ds = m_Device->CreateDescriptorSet(sd);
        Require(ds.IsValid(), "descriptor allocation failed");
        for (const auto& binding : p.Meta.Sets[0].Bindings)
        {
            if (binding.Type == ShaderMetaBindingType::kCombinedImageSampler)
            {
                Image image{};
                if (binding.Name == "uSceneColor")
                    image = m_Scene;
                else if (binding.Name == "uDepth")
                    image = m_DrawDepth.Handle.IsValid() ? m_DrawDepth : m_Depth;
                else if (binding.Name == "uSkyBackdrop" || binding.Name == "ge_skyBackdrop")
                    image = m_Backdrop;
                else if (binding.Name == "uIntegrated" || binding.Name == "ge_volumetricFog")
                    image = m_Volume;
                else if (binding.Name == "uFogIrradianceCube" || binding.Name == "ge_volumetricFogIrradiance")
                    image = m_Cube;
                else
                    throw std::runtime_error("unexpected texture " + binding.Name + " in " + shader);
                m_Device->UpdateCombinedImageSamplerBinding(ds, binding.Binding, image.Handle, m_Sampler);
            }
            else if (binding.Type == ShaderMetaBindingType::kUniformBuffer)
            {
                BufferHandle buffer{};
                size_t size = 0;
                if (binding.Name.find("HeightFog") != std::string::npos)
                {
                    buffer = m_FogBuffer;
                    size = sizeof(HeightFogParamsUBO);
                }
                else if (binding.Name.find("VolumetricFog") != std::string::npos || binding.Name == "fog" ||
                         binding.Name == "FogParams")
                {
                    buffer = m_VolumetricBuffer;
                    size = sizeof(VolumetricFogParams);
                }
                else if (binding.Name.find("ViewParams") != std::string::npos)
                {
                    buffer = m_ViewBuffer;
                    size = sizeof(ViewParamsUBO);
                }
                else
                    throw std::runtime_error("unexpected uniform block " + binding.Name + " in " + shader);
                m_Device->UpdateBufferBinding(ds, binding.Binding, buffer, 0, size);
            }
            else if (binding.Name == "uExposure" || binding.Name == "ExposureHistory")
                m_Device->UpdateStorageBufferBinding(ds, binding.Binding, m_ExposureBuffer, 0,
                                                     GameEngine::Engine::Renderer::ExposureReadbackFeature::kStateBytes);
            else
                throw std::runtime_error("unexpected binding " + binding.Name + " in " + shader);
        }
        auto target = Allocate(1, 1);
        auto cl = m_Device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();
        cl->Barrier(
            ResourceBarrier::CreateTextureBarrier(target.Handle, ResourceState::Undefined, ResourceState::RenderTarget));
        RenderPassDesc rp{};
        rp.colorTargets[0] = target.Handle;
        rp.colorTargetCount = 1;
        rp.clearColor[0] = true;
        rp.colorStoreOp[0] = RenderPassDesc::StoreOp::Store;
        cl->BeginRenderPass(rp);
        cl->SetViewport(0.0f, 0.0f, 1.0f, 1.0f);
        cl->SetScissor(0, 0, 1, 1);
        cl->SetPipeline(p.Handle);
        cl->BindDescriptorSet(0, ds, p.Handle);
        if (!p.Meta.PushConstants.empty())
        {
            std::vector<uint8_t> bytes(p.Meta.PushConstants[0].Size, 0);
            std::memcpy(bytes.data(), pushConstants.data(), std::min(bytes.size(), pushConstants.size()));
            cl->SetPushConstantsById(0, bytes.data(), bytes.size(), 0);
        }
        cl->Draw(3, 1);
        cl->EndRenderPass();
        cl->Barrier(
            ResourceBarrier::CreateTextureBarrier(target.Handle, ResourceState::RenderTarget, ResourceState::CopySource));
        auto rb = m_Device->CreateReadbackBuffer(sizeof(Pixel), "HeightFogParity.Readback");
        Require(rb.IsValid(), "readback allocation failed");
        cl->CopyTextureToBuffer(target.Handle, rb, 1, 1, 0, 0, 0, 0);
        cl->End();
        m_Device->ExecuteCommandLists({cl.get()});
        m_Device->WaitForIdle();
        Pixel px{};
        auto* data = m_Device->MapBuffer(rb);
        Require(data != nullptr, "readback map failed");
        std::memcpy(px.data(), data, sizeof(px));
        m_Device->UnmapBuffer(rb);
        m_Device->DestroyBuffer(rb);
        m_Device->DestroyDescriptorSet(ds);
        m_Device->DestroyTexture(target.Handle);
        m_Images.pop_back();
        for (float channel : px)
            Require(std::isfinite(channel), "nonfinite output from " + shader);
        return px;
    }

    void SetView(const Pose& pose)
    {
        const ViewParamsUBO v = View(pose);
        m_Device->UpdateBuffer(m_ViewBuffer, 0, sizeof(v), &v);
    }

    void SetFog(const HeightFogParamsUBO& fog) { m_Device->UpdateBuffer(m_FogBuffer, 0, sizeof(fog), &fog); }

    // The fog of the resolved scene over an opaque surface of `color` at the pose's distance.
    Pixel PostProcess(const Pose& pose, const Pixel& color)
    {
        SetView(pose);
        Write(m_Scene, {color});
        Write(m_Depth, {Pixel{kNear / pose.Distance, 0, 0, 0}});
        return Draw("height_fog_pixel_probe");
    }

    // A surface of `color` and `alpha` at the same place, fogged in its own shader by the probe
    // `probe` (forward_fog_probe and its blend variants, or the volumetric fog's).
    Pixel Forward(const Pose& pose, const Pixel& color, float alpha, const std::string& probe)
    {
        SetView(pose);
        const Vector3 at = Target(pose);
        const float pc[8] = {color[0], color[1], color[2], alpha, at[0], at[1], at[2], 1.0f};
        std::vector<uint8_t> bytes(sizeof(pc));
        std::memcpy(bytes.data(), pc, sizeof(pc));
        return Draw(probe, bytes);
    }

    // An opaque surface whose scene colour is `behindColor`, `behindDistance` along the pose's ray,
    // seen through a nearer surface at the pose's distance that takes the fog afterwards
    // (forward_fog_probe_seen_through).
    Pixel SeenThrough(const Pose& pose, const Pixel& behindColor, float behindDistance)
    {
        SetView(pose);
        const Vector3 at = Target(pose);
        Pose behindPose = pose;
        behindPose.Distance = behindDistance;
        const Vector3 behind = Target(behindPose);
        const float pc[12] = {behindColor[0], behindColor[1], behindColor[2], 1.0f, at[0],     at[1],
                              at[2],          1.0f,           behind[0],      behind[1], behind[2], 1.0f};
        std::vector<uint8_t> bytes(sizeof(pc));
        std::memcpy(bytes.data(), pc, sizeof(pc));
        return Draw("forward_fog_probe_seen_through", bytes);
    }

    // The VolumetricFog composite over an opaque surface of `color` at the pose's distance, blended
    // as its pipeline blends (scene * transmittance + in-scatter).
    Pixel Composite(const Pose& pose, const Pixel& color, const VolumetricFogParams& fog)
    {
        SetView(pose);
        m_Device->UpdateBuffer(m_VolumetricBuffer, 0, sizeof(fog), &fog);
        // The composite's taps, as volumetric_fog_composite.frag places them: the pixel's centre and
        // one froxel either way across and down. Each tap's texel holds the reversed-Z depth of the
        // point the pose's distance away along the tap's own ray (view direction (x, y, -1) at NDC
        // (x, y), so depth = near * |(x, y, -1)| / distance).
        std::vector<Pixel> depth(size_t(kSphereDepthSize) * kSphereDepthSize, Pixel{});
        const float offsets[5][2] = {{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}};
        for (const auto& o : offsets)
        {
            const float u = 0.5f + o[0] / float(kGridW), v = 0.5f + o[1] / float(kGridH);
            const uint32_t px = uint32_t(u * kSphereDepthSize), py = uint32_t(v * kSphereDepthSize);
            const float x = u * 2.0f - 1.0f, y = (1.0f - v) * 2.0f - 1.0f;
            depth[size_t(py) * kSphereDepthSize + px] = {kNear * std::sqrt(x * x + y * y + 1.0f) / pose.Distance, 0, 0, 0};
        }
        Write(m_SphereDepth, depth);
        m_DrawDepth = m_SphereDepth;
        const Pixel fogged = Draw("volumetric_fog_composite");
        m_DrawDepth = {};
        return {color[0] * fogged[3] + fogged[0], color[1] * fogged[3] + fogged[1], color[2] * fogged[3] + fogged[2], 1};
    }

    Pixel ForwardVolumetric(const Pose& pose, const Pixel& color, float alpha, const std::string& probe,
                            const VolumetricFogParams& fog)
    {
        m_Device->UpdateBuffer(m_VolumetricBuffer, 0, sizeof(fog), &fog);
        return Forward(pose, color, alpha, probe);
    }

    // Every pose, inside the volume and past it: the opaque surface and the surface fogged in its own
    // shader agree, and each blend takes off exactly its share of the in-scatter. `adjust` changes
    // the base fog for the case.
    template <class Adjust>
    void CheckVolumetricParity(const std::string& name, Adjust adjust)
    {
        const Pixel color{0.9f, 0.35f, 0.1f, 1.0f};
        const Pixel black{0, 0, 0, 1};
        float strongest = 0;
        for (Pose pose : Poses())
            for (float distance : {35.0f, 260.0f, 790.0f, 1300.0f, 6000.0f})
            {
                pose.Distance = distance;
                VolumetricFogParams fog = BaseVolumetricFog(pose);
                adjust(fog);
                const Pixel opaque = Composite(pose, color, fog);
                const Pixel inScatter = Composite(pose, black, fog);
                const std::string what = name + ", " + Describe(pose);
                ExpectNear(opaque, ForwardVolumetric(pose, color, 1.0f, "volumetric_fog_forward_probe", fog),
                           what + ", straight alpha");
                Pixel additive{}, premultiplied{};
                for (int c = 0; c < 3; ++c)
                {
                    additive[c] = opaque[c] - inScatter[c];
                    premultiplied[c] = opaque[c] - 0.6f * inScatter[c];
                    strongest = std::max(strongest, std::abs(opaque[c] - color[c]));
                }
                ExpectNear(additive, ForwardVolumetric(pose, color, 1.0f, "volumetric_fog_forward_probe_additive", fog),
                           what + ", additive");
                ExpectNear(premultiplied,
                           ForwardVolumetric(pose, color, 0.4f, "volumetric_fog_forward_probe_premultiplied", fog),
                           what + ", premultiplied at alpha 0.4");
                if (HasFatalFailure() || HasNonfatalFailure())
                    return;
            }
        EXPECT_GT(strongest, 0.3f) << name << ": the fog barely changes the scene in any pose";
    }

    static std::vector<Pose> Poses()
    {
        std::vector<Pose> poses;
        for (float height : {15.0f, 350.0f})
            for (float yaw : {0.0f, 128.0f})
                for (float pitch : {-35.0f, -8.0f, 0.0f, 6.0f, 30.0f})
                    for (float distance : {20.0f, 150.0f, 600.0f, 1400.0f, 2800.0f})
                        poses.push_back(Pose{{40.0f, height, -25.0f}, yaw, pitch, distance});
        return poses;
    }

    static std::string Describe(const Pose& pose)
    {
        return "camera height " + std::to_string(pose.Camera.y) + ", yaw " + std::to_string(pose.YawDeg) +
               ", pitch " + std::to_string(pose.PitchDeg) + ", distance " + std::to_string(pose.Distance);
    }

    static void ExpectNear(const Pixel& expected, const Pixel& actual, const std::string& what)
    {
        for (int c = 0; c < 3; ++c)
            EXPECT_NEAR(actual[c], expected[c], 2e-5f + 2e-4f * std::abs(expected[c])) << what << ", channel " << c;
    }

    // Every pose under `fog`: the scene's fog and the surface fogged in its own shader agree, and each
    // blend takes off exactly its share of the in-scatter.
    void CheckParity(const HeightFogParamsUBO& fog, const std::string& name)
    {
        SetFog(fog);
        const Pixel color{0.9f, 0.35f, 0.1f, 1.0f};
        const Pixel black{0, 0, 0, 1};
        float strongest = 0;
        for (const Pose& pose : Poses())
        {
            const Pixel opaque = PostProcess(pose, color);
            const Pixel inScatter = PostProcess(pose, black);
            const std::string what = name + ", " + Describe(pose);
            ExpectNear(opaque, Forward(pose, color, 1.0f, "forward_fog_probe"), what + ", straight alpha");
            Pixel additive{}, premultiplied{};
            for (int c = 0; c < 3; ++c)
            {
                additive[c] = opaque[c] - inScatter[c];
                premultiplied[c] = opaque[c] - 0.6f * inScatter[c];
                strongest = std::max(strongest, std::abs(opaque[c] - color[c]));
            }
            ExpectNear(additive, Forward(pose, color, 1.0f, "forward_fog_probe_additive"), what + ", additive");
            ExpectNear(premultiplied, Forward(pose, color, 0.4f, "forward_fog_probe_premultiplied"),
                       what + ", premultiplied at alpha 0.4");
            if (HasFatalFailure() || HasNonfatalFailure())
                return;
        }
        // The fog must matter in these poses, or agreement proves nothing.
        EXPECT_GT(strongest, 0.3f) << name << ": the fog barely changes the scene in any pose";
    }

    std::unique_ptr<IDevice> m_Device;
    SamplerHandle m_Sampler{};
    BufferHandle m_ViewBuffer{}, m_FogBuffer{}, m_VolumetricBuffer{}, m_ExposureBuffer{};
    Image m_Backdrop{}, m_Depth{}, m_Scene{}, m_Volume{}, m_Cube{}, m_SphereDepth{}, m_DrawDepth{};
    std::vector<Image> m_Images;
    std::map<std::string, Pipeline> m_Pipelines;
};
} // namespace

TEST_F(FogForwardParity, HeightFogFixedColourFogAgreesWithTheResolvedScenesFogAtTheSameDistance)
{
    CheckParity(BaseFog(), "fixed colour");
}

TEST_F(FogForwardParity, HeightFogPartialIntensityAgreesWithTheResolvedScenesFog)
{
    HeightFogParamsUBO fog = BaseFog();
    fog.intensity = 0.65f;
    CheckParity(fog, "intensity 0.65");
}

TEST_F(FogForwardParity, HeightFogDistanceOnlyAndHeightOnlyFogAgreeWithThePostProcess)
{
    HeightFogParamsUBO fog = BaseFog();
    fog.flags = HeightFogFlagDistanceEnabled;
    CheckParity(fog, "distance only");
    fog.flags = HeightFogFlagHeightEnabled;
    fog.density = 2.0f;
    CheckParity(fog, "height only");
}

// SmoothLength 0 gives a hard start at MinDistance: IsHeightFogActive stays true, forward and
// resolved-scene fog agree, and transmittance matches exp(-extinction * max(0, d - minDist)).
TEST_F(FogForwardParity, HeightFogZeroSmoothLengthMatchesHardStartAnalyticalAndForwardParity)
{
    GameEngine::Engine::Renderer::PostProcessSettings post{};
    post.HeightFogIntensity = 1.0f;
    post.HeightFogDensity = 0.5f;
    post.HeightFogMaxOpacity = 1.0f;
    post.HeightFogMinDistance = 50.0f;
    post.HeightFogSmoothLength = 0.0f;
    post.HeightFogMaxDistance = 1000.0f;
    post.HeightFogDistanceFogEnabled = 1;
    post.HeightFogHeightFogEnabled = 0;
    post.HeightFogSkyEnabled = 0;
    post.HeightFogColorMode = static_cast<GameEngine::int32>(GameEngine::Components::HeightFogColorMode::FixedColor);
    post.HeightFogEmissiveR = 0.0f;
    post.HeightFogEmissiveG = 1.0f;
    post.HeightFogEmissiveB = 0.0f;
    post.HeightFogSunIntensity = 0.0f;
    ASSERT_TRUE(post.IsHeightFogActive()) << "SmoothLength 0 must keep distance fog active";

    HeightFogParamsUBO fog{};
    GameEngine::Engine::Renderer::FillHeightFogParamsUBO(post, fog);
    ASSERT_NE((fog.flags & HeightFogFlagDistanceEnabled), 0);
    ASSERT_FLOAT_EQ(fog.smoothLength, 0.0f);

    CheckParity(fog, "distance hard start");

    SetFog(fog);
    const Pixel red{1.0f, 0.0f, 0.0f, 1.0f};
    const float extinction = 4.0f * post.HeightFogDensity * post.HeightFogDensity / post.HeightFogMaxDistance;
    for (const float distance : {40.0f, 50.0f, 250.0f, 550.0f, 950.0f})
    {
        const Pose pose{{40.0f, 15.0f, -25.0f}, 0.0f, 0.0f, distance};
        const float expectedTransmittance =
            std::exp(-extinction * std::max(0.0f, distance - post.HeightFogMinDistance));
        const Pixel forward = Forward(pose, red, 1.0f, "forward_fog_probe");
        const Pixel resolved = PostProcess(pose, red);
        EXPECT_NEAR(forward[0], expectedTransmittance, 5e-4f) << "forward T at d=" << distance;
        EXPECT_NEAR(forward[1], 1.0f - expectedTransmittance, 5e-4f) << "forward opacity at d=" << distance;
        EXPECT_NEAR(resolved[0], expectedTransmittance, 5e-4f) << "resolved T at d=" << distance;
        EXPECT_NEAR(resolved[1], 1.0f - expectedTransmittance, 5e-4f) << "resolved opacity at d=" << distance;
    }
}

TEST_F(FogForwardParity, HeightFogSkyColourSourcesAgreeWithThePostProcess)
{
    HeightFogParamsUBO fog = BaseFog();
    fog.colorSource = static_cast<int32_t>(HeightFogColorSource::SkyConstant);
    fog.skyHorizonColorR = 0.55f;
    fog.skyHorizonColorG = 0.7f;
    fog.skyHorizonColorB = 0.95f;
    CheckParity(fog, "sky constant");
    // The backdrop read by direction, so a wrong direction on either side shows.
    fog.colorSource = static_cast<int32_t>(HeightFogColorSource::SkyHdri);
    fog.skyHorizonScale = 1.0f;
    CheckParity(fog, "sky HDRI");
}

TEST_F(FogForwardParity, HeightFogNoisyFogAgreesWithTheResolvedScenesFog)
{
    HeightFogParamsUBO fog = BaseFog();
    fog.flags |= HeightFogFlagNoiseEnabled;
    fog.noiseStrength = 0.6f;
    fog.noiseScale = 60.0f;
    fog.noiseTime = 3.25f;
    fog.noiseVelX = 4.0f;
    CheckParity(fog, "noise");
}

// The ocean shows its seabed through the scene colour, where the seabed already took the fog of its own
// distance, and then takes the fog of its own: the bed comes out fogged once, as a surface of the
// bed's colour at the water's distance is.
TEST_F(FogForwardParity, HeightFogSurfaceSeenThroughANearerSurfaceIsFoggedOnceByTheNearerDistance)
{
    SetFog(BaseFog());
    const Pixel color{0.9f, 0.35f, 0.1f, 1.0f};
    float strongestDoubleFog = 0;
    for (Pose pose : Poses())
    {
        const float behindDistance = pose.Distance * 1.25f + 8.0f;
        Pose behindPose = pose;
        behindPose.Distance = behindDistance;
        const Pixel grab = Forward(behindPose, color, 1.0f, "forward_fog_probe");
        const Pixel once = Forward(pose, color, 1.0f, "forward_fog_probe");
        ExpectNear(once, SeenThrough(pose, grab, behindDistance), Describe(pose));
        // The fog taken twice, which the probe must not give: the instrument can tell them apart.
        const Pixel twice = Forward(pose, grab, 1.0f, "forward_fog_probe");
        for (int c = 0; c < 3; ++c)
            strongestDoubleFog = std::max(strongestDoubleFog, std::abs(twice[c] - once[c]));
        if (HasFatalFailure() || HasNonfatalFailure())
            return;
    }
    EXPECT_GT(strongestDoubleFog, 0.1f) << "the fog taken twice barely differs from once in any pose";
}

// A seabed the fog leaves almost nothing of (Max Opacity 1, the distance and the height layers summed,
// the seabed past the fog's reach and below its base): its transmittance is under the floor, so the
// rounding of its scene colour comes back amplified by at most the floor's 1024, not by 1 / T.
TEST_F(FogForwardParity, HeightFogSurfaceTheFogAlmostHidesSeenThroughANearerSurfaceBoundsItsRecoveredLight)
{
    HeightFogParamsUBO fog = BaseFog();
    fog.maxOpacity = 1.0f;
    fog.density = 1.0f;
    fog.minDistance = 0.0f;
    fog.smoothLength = 1.0f;
    fog.baseHeight = 200.0f;
    fog.layerMode = 1;
    SetFog(fog);
    const Pixel color{0.9f, 0.35f, 0.1f, 1.0f};
    const Pixel black{0, 0, 0, 1};
    Pose pose{{40.0f, 15.0f, -25.0f}, 0.0f, -8.0f, 20.0f};
    const float behindDistance = 3500.0f;
    Pose behindPose = pose;
    behindPose.Distance = behindDistance;
    const Pixel behindFog = Forward(behindPose, black, 1.0f, "forward_fog_probe");
    const float behindTransmittance = (Forward(behindPose, color, 1.0f, "forward_fog_probe")[0] - behindFog[0]) / color[0];
    ASSERT_LT(behindTransmittance, 1.0f / 1024.0f) << "the seabed must be under the floor, or the case proves nothing";
    const Pixel nearFog = Forward(pose, black, 1.0f, "forward_fog_probe");
    const float nearTransmittance = (Forward(pose, color, 1.0f, "forward_fog_probe")[0] - nearFog[0]) / color[0];
    // One rounding step of a half-float scene colour near 1, above the fog's light.
    const float rounding = 1.0f / 512.0f;
    const Pixel grab{behindFog[0] + rounding, behindFog[1] + rounding, behindFog[2] + rounding, 1};
    const Pixel seen = SeenThrough(pose, grab, behindDistance);
    for (int c = 0; c < 3; ++c)
    {
        EXPECT_GE(seen[c], nearFog[c] - 1e-5f) << "channel " << c;
        EXPECT_LE(seen[c], nearFog[c] + rounding * 1024.0f * nearTransmittance * 1.001f) << "channel " << c;
    }
}

// A scene colour darker than the fog's light at the seabed (a texel the filtered grab mixes across a
// depth edge, or plain black): no radiance below zero comes back, so the water shows its own fog's light.
TEST_F(FogForwardParity, HeightFogSceneColourDarkerThanTheFogSeenThroughANearerSurfaceIsTheNearerFogsLight)
{
    SetFog(BaseFog());
    const Pixel black{0, 0, 0, 1};
    Pose pose{{40.0f, 15.0f, -25.0f}, 0.0f, -8.0f, 150.0f};
    const float behindDistance = 600.0f;
    const Pixel nearFog = Forward(pose, black, 1.0f, "forward_fog_probe");
    EXPECT_GT(nearFog[0], 0.01f) << "the water's fog must give light, or the case proves nothing";
    ExpectNear(nearFog, SeenThrough(pose, black, behindDistance), Describe(pose));
}

TEST_F(FogForwardParity, VolumetricFogAgreesWithTheCompositeInsideAndPastTheVolume)
{
    CheckVolumetricParity("volumetric", [](VolumetricFogParams&) {});
}

TEST_F(FogForwardParity, VolumetricFogLitByIrradiancePastTheVolumeAgreesWithTheComposite)
{
    CheckVolumetricParity("volumetric with IBL", [](VolumetricFogParams& fog) { fog.densityParams[3] = 1.0f; });
}

// Away from a planet's pole the cube's sky is along the bake eye's up, not +Y: both sides read it there.
TEST_F(FogForwardParity, VolumetricFogLitByIrradianceAlongATiltedUpAgreesWithTheComposite)
{
    CheckVolumetricParity("volumetric with IBL along a tilted up", [](VolumetricFogParams& fog) {
        fog.densityParams[3] = 1.0f;
        fog.iblUp[0] = 0.6f;
        fog.iblUp[1] = 0.0f;
        fog.iblUp[2] = 0.8f;
    });
}

TEST_F(FogForwardParity, LocalVolumetricFogStopsAtTheVolumeAsTheCompositeDoes)
{
    // Not global: nothing past the volume's far plane, on either side.
    CheckVolumetricParity("local volumetric", [](VolumetricFogParams& fog) { fog.heightParams[3] = 0.0f; });
}
