#include "Rendering/Sky/SkyRenderer.h"

#include "StarCatalog.h"
#include "Types/PathUtils.h"

#include "Rendering/Common/Utils.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/DeviceFormatting.h"
#include "Rendering/Core/Pipeline/PipelineDescTranslator.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Sky/SkyViewLutAltitude.h"
#include "Rendering/Materials/Shader/ShaderLayoutShape.h"

#include "FileSystem/SharedFileRead.h"
#include "Image/Decode.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector4.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/Utils/TextureUploadHelpers.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

namespace
{
// Must match SkyRenderNode / sky_render.frag: skyboxParams.y < 0 selects procedural sky LUT sampling.
constexpr float kSkyHdriProceduralSentinel = -1.0f;

// A computed LUT rests at ShaderResource between frames, also when it is stale. Before the first dispatch it holds no
// texels, and the graph takes its content as undefined.
constexpr ResourceState LutStateBetweenFrames(bool computed)
{
    return computed ? ResourceState::ShaderResource : ResourceState::Common;
}

} // namespace

Image::Image8 DecodeSkyPicture(const std::filesystem::path& path)
{
    ByteBuffer fileBytes;
    if (!ReadFileBytesShared(path, fileBytes))
        return {};
    return Image::Decode8({fileBytes.Data(), fileBytes.Size()}, PathToNativeUtf8(path), Image::DecodeChannels::Rgba);
}

namespace
{

TextureHandle LoadSkyTexture2D(IDevice* device, const std::filesystem::path& path, TextureFormat format, const char* debugName)
{
    if (!device)
        return {};

    const Image::Image8 decoded = DecodeSkyPicture(path);
    if (!decoded.Valid)
        return {};

    TextureDesc td{};
    td.width = decoded.Width;
    td.height = decoded.Height;
    td.mipLevels = 1;
    td.arrayLayers = 1;
    td.format = static_cast<uint32_t>(format);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource)
             | static_cast<uint32_t>(TextureUsage::TransferDst);
    td.persistent = true;
    td.debugName = debugName;
    TextureHandle texture = device->CreateTexture(td);
    if (texture.IsValid())
        UploadTexture2D(device, texture, decoded.Pixels.data(), td.width, td.height, td.width * 4u, debugName);
    return texture;
}

// Resolve a set0 binding index from reflected shader meta by name. Only the
// index is trusted from reflection (the reflected type enum is unreliable for
// images); a miss falls back to the GLSL literal with a warning so the C++
// binds keep working while the divergence stays diagnosable.
uint32_t ResolveSet0Binding(const ShaderMeta& meta, const char* name, uint32_t fallback,
                            const char* pkgName)
{
    for (const auto& s : meta.Sets)
    {
        if (s.Set != 0)
            continue;
        for (const auto& b : s.Bindings)
            if (b.Name == name)
                return b.Binding;
        break;
    }
    Logger::Log::Warning("SkyRenderer: failed to resolve set0 binding '{}' in {} from reflection; "
                         "falling back to literal {}",
                         name, pkgName, fallback);
    return fallback;
}

// The texel format a kernel declares for a set 0 storage image (its GLSL layout qualifier, from the
// package's reflection), or TextureFormat{} when the image is absent or declares none.
TextureFormat DeclaredStorageFormat(const ShaderMeta& meta, const char* name)
{
    for (const auto& s : meta.Sets)
    {
        if (s.Set != 0)
            continue;
        for (const auto& b : s.Bindings)
            if (b.Name == name && b.Image)
                return static_cast<TextureFormat>(b.Image->Format);
    }
    return TextureFormat{};
}

TextureHandle CreateSolidSkyTexture2D(IDevice* device, uint32_t rgba, TextureFormat format, const char* debugName)
{
    if (!device)
        return {};

    TextureDesc td{};
    td.width = 1;
    td.height = 1;
    td.mipLevels = 1;
    td.arrayLayers = 1;
    td.format = static_cast<uint32_t>(format);
    td.usage = static_cast<uint32_t>(TextureUsage::ShaderResource)
             | static_cast<uint32_t>(TextureUsage::TransferDst);
    td.persistent = true;
    td.debugName = debugName;

    TextureHandle texture = device->CreateTexture(td);
    if (texture.IsValid())
        UploadTexture2D(device, texture, &rgba, td.width, td.height, sizeof(rgba), debugName);
    return texture;
}

// True when two planets are the same planet: center, radius, atmosphere and kind.
bool IsSamePlanet(const SkyPlanet& a, const SkyPlanet& b)
{
    return a.Center == b.Center && a.Radius == b.Radius &&
           a.AtmosphereHeight == b.AtmosphereHeight && a.Spherical == b.Spherical;
}
} // namespace

SkyRenderer::SkyRenderer() = default;

SkyRenderer::~SkyRenderer()
{
    DestroyResources();
}

void SkyRenderer::DestroyResources()
{
    if (!m_Device)
        return;

    if (m_TransmittanceLutTex.IsValid())
        m_Device->DestroyTexture(m_TransmittanceLutTex);
    for (const TextureHandle skyViewLut : {m_SkyViewLutTex, m_SurfaceSkyViewLutTex})
    {
        if (skyViewLut.IsValid())
            m_Device->DestroyTexture(skyViewLut);
    }
    if (m_MultiscatterLutTex.IsValid())
        m_Device->DestroyTexture(m_MultiscatterLutTex);
    if (m_LinearSampler.IsValid())
        m_Device->DestroySampler(m_LinearSampler);
    if (m_SkyViewSampler.IsValid())
        m_Device->DestroySampler(m_SkyViewSampler);
    if (m_StarSSBO.IsValid())
        m_Device->DestroyBuffer(m_StarSSBO);
    if (m_MoonFullTexture.IsValid())
        m_Device->DestroyTexture(m_MoonFullTexture);
    m_SkyIrradianceTableRing.Destroy(m_Device);

    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i)
    {
        if (m_SkyViewLutSkyUBO[i].IsValid())   m_Device->DestroyBuffer(m_SkyViewLutSkyUBO[i]);
        if (m_SkyViewLutAtmoUBO[i].IsValid())   m_Device->DestroyBuffer(m_SkyViewLutAtmoUBO[i]);
        if (m_MultiscatterAtmoUBO[i].IsValid()) m_Device->DestroyBuffer(m_MultiscatterAtmoUBO[i]);
        if (m_SkyRenderUBO[i].IsValid())         m_Device->DestroyBuffer(m_SkyRenderUBO[i]);
        if (m_TransmittanceAtmoUBO[i].IsValid()) m_Device->DestroyBuffer(m_TransmittanceAtmoUBO[i]);
        if (m_RenderAtmoUBO[i].IsValid())        m_Device->DestroyBuffer(m_RenderAtmoUBO[i]);
    }

    m_TransmittanceLutTex = {};
    m_SkyViewLutTex = {};
    m_SurfaceSkyViewLutTex = {};
    m_MultiscatterLutTex = {};
    m_StarSSBO = {};
    m_SkyHorizonMeanId = {};
    m_MoonFullTexture = {};
    m_StarCount = 0;
    m_LinearSampler = {};
    m_SkyViewSampler = {};
    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i)
    {
        m_SkyViewLutSkyUBO[i] = {};
        m_SkyViewLutAtmoUBO[i] = {};
        m_MultiscatterAtmoUBO[i] = {};
        m_SkyRenderUBO[i] = {};
        m_TransmittanceAtmoUBO[i] = {};
        m_RenderAtmoUBO[i] = {};
    }
}

void SkyRenderer::ReprovisionAfterDeviceRebuild()
{
    if (!m_Device)
        return;
    IDevice* device = m_Device;
    // Moon art is lazily loaded (EnsureMoonFullTexture guards on IsValid); zero the
    // dead handle so it reloads.
    m_MoonFullTexture = {};
    // The surface LUT is created on first use: zero the dead handle so it is created again.
    m_SurfaceSkyViewLutTex = {};
    // Initialize resets m_TransmittanceComputed only: reset the other LUT states so every LUT
    // recomputes into its fresh texture.
    m_CameraSkyViewLutState.Reset();
    m_SurfaceSkyViewLutState.Reset();
    m_MultiscatterComputedOnce = false;
    m_SkyHorizonMeanId = {};
    // The table's ring died with the device: drop it and its reading, and dispatch the table again.
    m_SkyIrradianceTableRing.Destroy(device);
    m_SkyIrradianceTableDispatched = false;
    m_HasSkyIrradianceTable = false;
    // Recreates every LUT/sampler/UBO/star handle over the dead ones (unconditional
    // overwrite, no destroy -> no double-free) and re-interns the pipelines.
    Initialize(device, m_Config);
}

TextureHandle SkyRenderer::EnsureMoonFullTexture()
{
    if (m_MoonFullTexture.IsValid() || !m_Device)
        return m_MoonFullTexture;

    // With no root there is nothing to resolve against. Deliberately NOT falling back to
    // the bare relative path: that resolves against the process working directory, which is
    // the defect this replaced — it finds the repo on a developer's machine and the wrong
    // file (or nothing) anywhere else.
    // make_preferred so the path a human reads in the warning below is spelled in one
    // separator, not the '\' of the root joined to the '/' of the relative constant.
    std::filesystem::path path;
    if (!m_Config.installAssetsRoot.empty())
        path = (m_Config.installAssetsRoot / kSkyMoonFullTextureRelativePath).make_preferred();

    if (!path.empty())
        m_MoonFullTexture = LoadSkyTexture2D(m_Device, path, TextureFormat::RGBA8_SRGB, "SkyMoonFull");

    if (!m_MoonFullTexture.IsValid())
    {
        // The substitute keeps the sky render descriptor complete, and a transparent moon is
        // indistinguishable from a working night sky — so say what is missing, and name the
        // root too, so an unset root reads differently from a missing file. Runs once per
        // device: the fallback handle is itself valid, so the guard above stops the repeat.
        Logger::Log::Warning("SkyRenderer: moon texture not loaded (resolved '{}', install "
                             "assets root '{}') — the moon will not render. The build stages "
                             "it next to the executable; check the staged Assets tree.",
                             PathToUtf8(path), PathToUtf8(m_Config.installAssetsRoot));
        m_MoonFullTexture = CreateSolidSkyTexture2D(m_Device, 0x00000000u, TextureFormat::RGBA8_SRGB, "SkyMoonFallbackTransparent");
    }
    return m_MoonFullTexture;
}

TextureFormat SkyRenderer::SkyViewLutFormat(ShaderSourceKind kernels)
{
    return kernels == ShaderSourceKind::Wgsl ? TextureFormat::R16G16B16A16_FLOAT
                                             : TextureFormat::R32G32B32A32_FLOAT;
}

float SkyRenderer::TrackSurfaceBakeAltitude(const SkySettings& settings, const Mathematics::Vector3& camera,
                                            double timeSeconds, std::optional<float> cubesBakeAltitudeMeters)
{
    // Meters: the cubes hold the current height when their eye is this close to it.
    constexpr float kCubesHoldToleranceMeters = 0.5f;
    const SkyPlanet& planet = settings.planet;
    const bool newScene = !m_SurfaceBakeTracked || settings.groundWorldId != m_SurfaceBakeWorldId ||
                          !IsSamePlanet(planet, m_SurfaceBakePlanet);
    // The target keeps the hold of SkyLightingBakeAltitude, so the walk ends where the rule without a walk would be.
    m_SurfaceBakeTarget =
        SkyLightingBakeAltitude(settings.groundAltitudeUnderCamera / planet.AtmosphereScale(), m_SurfaceBakeTarget);
    const float target = m_SurfaceBakeTarget;
    const bool cut =
        IsSkyLightCut(newScene, (camera - m_SurfaceBakeCamera).Length(), timeSeconds - m_SurfaceBakeTimeSeconds);
    m_SurfaceBakeTracked = true;
    m_SurfaceBakeWorldId = settings.groundWorldId;
    m_SurfaceBakePlanet = planet;
    m_SurfaceBakeCamera = camera;
    m_SurfaceBakeTimeSeconds = timeSeconds;
    if (cut || !cubesBakeAltitudeMeters || target == m_SurfaceBakeAltitude)
    {
        m_SurfaceBakeAltitude = target;
        m_SurfaceBakeHeldCalls = 0;
        m_SurfaceBakeStepTimeSeconds = timeSeconds;
        return m_SurfaceBakeAltitude;
    }
    // A step waits until the cubes hold the current height (or the hold times out) and the clock gives it time.
    const bool cubesHoldIt = std::fabs(*cubesBakeAltitudeMeters - m_SurfaceBakeAltitude) <= kCubesHoldToleranceMeters;
    if (!cubesHoldIt && ++m_SurfaceBakeHeldCalls < kSkyLightingBakeHoldCalls)
        return m_SurfaceBakeAltitude;
    const double sinceStep = timeSeconds - m_SurfaceBakeStepTimeSeconds;
    if (sinceStep < kSkyLightingBakeStepSeconds)
        return m_SurfaceBakeAltitude;
    m_SurfaceBakeAltitude = StepSkyLightingBakeAltitude(m_SurfaceBakeAltitude, target, sinceStep);
    m_SurfaceBakeHeldCalls = 0;
    m_SurfaceBakeStepTimeSeconds = timeSeconds;
    return m_SurfaceBakeAltitude;
}

bool SkyRenderer::EnsureSurfaceSkyViewLut()
{
    if (m_SurfaceSkyViewLutTex.IsValid())
        return true;
    m_SurfaceSkyViewLutTex = CreateSkyViewLut("Sky_View_LUT_Surface");
    m_SurfaceSkyViewLutState.Reset();
    return m_SurfaceSkyViewLutTex.IsValid();
}

TextureHandle SkyRenderer::CreateSkyViewLut(const char* debugName) const
{
    TextureDesc d{};
    d.width = m_Config.skyViewLutWidth;
    d.height = m_Config.skyViewLutHeight;
    d.format = static_cast<uint32_t>(SkyViewLutFormat(m_Device->PreferredShaderSource()));
    d.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource);
    d.debugName = debugName;
    return m_Device->CreateTexture(d);
}

RenderGraph::RGTexture SkyRenderer::ImportSkyViewLut(RenderGraph::RGFrame& frame, SkyViewLut lut) const
{
    const bool surface = lut == SkyViewLut::Surface;
    // The format makes the LUT readable by the render graph's readback (capture_resource).
    return frame.ImportExternalTexture(
        surface ? "Sky_View_LUT_Surface" : "Sky_View_LUT", surface ? m_SurfaceSkyViewLutTex : m_SkyViewLutTex,
        LutStateBetweenFrames(SkyViewLutState(lut).IsComputed()), SkyViewLutFormat(m_Device->PreferredShaderSource()));
}

RenderGraph::RGTexture SkyRenderer::ImportTransmittanceLut(RenderGraph::RGFrame& frame) const
{
    return frame.ImportExternalTexture("Sky_Transmittance_LUT", m_TransmittanceLutTex,
                                       LutStateBetweenFrames(m_TransmittanceComputed));
}

RenderGraph::RGTexture SkyRenderer::ImportMultiscatterLut(RenderGraph::RGFrame& frame) const
{
    return frame.ImportExternalTexture("Sky_Multiscatter_LUT", m_MultiscatterLutTex,
                                       LutStateBetweenFrames(m_MultiscatterComputedOnce));
}

RenderGraph::RGBuffer SkyRenderer::ImportSkyHorizonMean(RenderGraph::RGFrame& frame)
{
    constexpr const char* kName = "Sky_Horizon_Mean";
    // The first import of the frame decides the fill: a later importer of a fresh buffer comes after the writer.
    const bool firstImportOfFrame = !frame.FindBuffer(kName).IsValid();
    BufferDesc desc{};
    desc.size = sizeof(Mathematics::Vector4);
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc | BufferUsage::TransferDst);
    desc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    desc.debugName = kName;
    bool needsZeroInit = false;
    const RenderGraph::RGBuffer buffer = frame.ImportPersistentBuffer(kName, desc, &needsZeroInit);
    if (buffer.IsValid() && needsZeroInit && firstImportOfFrame)
        frame.AddBufferZeroInit(buffer, "ZeroInit.Sky_Horizon_Mean");
    return buffer;
}

bool SkyRenderer::Initialize(IDevice* device, const Config& config)
{
    m_Device = device;
    m_Config = config;
    m_TransmittanceComputed = false;

    // Every reader filters the sky-view LUT linearly, so an RGBA32F LUT needs a device that filters
    // 32-bit floats. Vulkan reports true by default. Metal and WebGPU report what the device can do,
    // and a device that loads SPIR-V kernels without it would sample the LUT as black. Refuse that
    // device here, by name.
    const TextureFormat skyViewFormat = SkyViewLutFormat(m_Device->PreferredShaderSource());
    if (skyViewFormat == TextureFormat::R32G32B32A32_FLOAT && !m_Device->GetCapabilities().supportsFilterableFloat32)
    {
        Logger::Log::Error("SkyRenderer: this device loads SPIR-V kernels but cannot filter 32-bit float textures "
                           "(RenderingDeviceCapabilities::supportsFilterableFloat32 is false), and the sky-view LUT "
                           "is RGBA32F. The physical sky is not supported on this device: use a device that filters "
                           "32-bit float textures, or a backend that loads WGSL kernels.");
        return false;
    }

    {
        TextureDesc d{};
        d.width = m_Config.transmittanceLutWidth;
        d.height = m_Config.transmittanceLutHeight;
        d.format = (uint32_t)TextureFormat::R16G16B16A16_FLOAT;
        d.usage = (uint32_t)(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource);
        d.debugName = "Sky_Transmittance_LUT";
        m_TransmittanceLutTex = m_Device->CreateTexture(d);
    }
    m_SkyViewLutTex = CreateSkyViewLut("Sky_View_LUT");
    {
        TextureDesc d{};
        d.width = m_Config.multiscatterLutSize;
        d.height = m_Config.multiscatterLutSize;
        d.format = (uint32_t)TextureFormat::R16G16B16A16_FLOAT;
        d.usage = (uint32_t)(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource);
        d.debugName = "Sky_Multiscatter_LUT";
        m_MultiscatterLutTex = m_Device->CreateTexture(d);
    }

    {
        // Fully-clamped sampler for the transmittance / multiscatter / moon reads,
        // whose UVs are parametric (no wrap at the edges).
        SamplerDesc sd{};
        sd.minFilter = 1;    // Linear
        sd.magFilter = 1;    // Linear
        sd.addressModeU = 2; // ClampToEdge
        sd.addressModeV = 2; // ClampToEdge
        m_LinearSampler = m_Device->CreateSampler(sd);
    }
    {
        // Sky-view LUT reads only: u is the full-circle azimuth, so it must Repeat
        // to wrap seamlessly across u=0/1; v is the elevation, clamped at the poles.
        SamplerDesc sd{};
        sd.minFilter = 1;    // Linear
        sd.magFilter = 1;    // Linear
        sd.addressModeU = 0; // Repeat (lat-long azimuth wrap)
        sd.addressModeV = 2; // ClampToEdge (elevation poles)
        m_SkyViewSampler = m_Device->CreateSampler(sd);
    }

    m_FramesInFlight = m_Device->GetFramesInFlight();
    if (m_FramesInFlight > kMaxFramesInFlight)
        m_FramesInFlight = kMaxFramesInFlight;

    for (uint32_t i = 0; i < m_FramesInFlight; ++i)
    {
        auto makeUBO = [&](size_t size, const char* name) -> BufferHandle {
            BufferDesc bd{};
            bd.size = size;
            bd.usage = static_cast<uint32_t>(BufferUsage::Uniform);
            bd.memoryUsage = BufferMemoryUsage::Upload;
            // FrameSlotted: one element of a ring exactly as deep as the device paces.
            // SkyRenderNode fills it from its pass execute lambdas, which run behind
            // BeginFrame; a fill from anywhere earlier would race a frame in flight.
            bd.flags = BufferCreateFlags::PersistentlyMapped | BufferCreateFlags::FrameSlotted;
            bd.debugName = name;
            return m_Device->CreateBuffer(bd);
        };

        std::string suffix = ".Frame" + std::to_string(i);
        m_SkyViewLutSkyUBO[i]   = makeUBO(sizeof(SkyUBOGPU), ("Sky_LUT_SkyUBO" + suffix).c_str());
        m_SkyViewLutAtmoUBO[i]  = makeUBO(sizeof(AtmosphereParametersGPU), ("Sky_LUT_AtmoUBO" + suffix).c_str());
        m_MultiscatterAtmoUBO[i] = makeUBO(sizeof(AtmosphereParametersGPU), ("Sky_MS_AtmoUBO" + suffix).c_str());
        m_SkyRenderUBO[i]       = makeUBO(sizeof(SkyUBOGPU), ("Sky_Render_SkyUBO" + suffix).c_str());
        m_TransmittanceAtmoUBO[i] = makeUBO(sizeof(AtmosphereParametersGPU), ("Sky_Trans_AtmoUBO" + suffix).c_str());
        m_RenderAtmoUBO[i]      = makeUBO(sizeof(AtmosphereParametersGPU), ("Sky_Render_AtmoUBO" + suffix).c_str());
    }

    GenerateStarCatalog();

    if (!CreatePipelines())
    {
        DestroyResources();
        return false;
    }

    return true;
}

bool SkyRenderer::CreatePipelines()
{
    if (!m_Device)
        return false;
    const ShaderSourceKind sourceKind = m_Device->PreferredShaderSource();

    // Transmittance Compute
    {
        ShaderPackage pkg{};
        std::string err;
        if (!LoadShaderPkg("Shaders/sky_transmittance_lut.shaderpkg", sourceKind, pkg, &err))
            return false;
        auto itCs = pkg.stageBytes.find("cs");
        if (itCs == pkg.stageBytes.end() || itCs->second.empty())
            return false;

        m_Bindings.Transmittance.TransLUT =
            ResolveSet0Binding(pkg.meta, "uTransLUT", 0, "sky_transmittance_lut");
        m_Bindings.Transmittance.Atmos =
            ResolveSet0Binding(pkg.meta, "uAtmos", 1, "sky_transmittance_lut");

        DescriptorSetLayoutDesc sl{};
        sl.bindings = {
            {m_Bindings.Transmittance.TransLUT, DescriptorType::StorageImage, 1, 0x20},
            {m_Bindings.Transmittance.Atmos, DescriptorType::UniformBuffer, 1, 0x20}
        // The LUT is rgba16f and the two LUT samplers filter rgba16f from
        // compute; WebGPU bakes both facts into the bind group layout and
        // rejects the pipeline if the defaults (RGBA8, unfilterable) stand.
        };
        for (auto& b : sl.bindings)
        {
            if (b.type == DescriptorType::StorageImage)
                b.storageTexelFormat = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
            if (b.type == DescriptorType::CombinedImageSampler)
                b.imageFilterableFloat = true;
        }
        m_TransmittancePipe.type = PipelineType::Compute;
        m_TransmittancePipe.computeShader = itCs->second;
        m_TransmittancePipe.descriptorSetLayouts.push_back(sl);
        m_TransmittancePipe.debugName = "Sky_Transmittance_Pipe";
    }

    // Multiscatter LUT Compute
    {
        ShaderPackage pkg{};
        std::string err;
        if (!LoadShaderPkg("Shaders/sky_multiscatter_lut.shaderpkg", sourceKind, pkg, &err))
            return false;
        auto itCs = pkg.stageBytes.find("cs");
        if (itCs == pkg.stageBytes.end() || itCs->second.empty())
            return false;

        m_Bindings.Multiscatter.MultiscatterLUT =
            ResolveSet0Binding(pkg.meta, "oMultiscatterLUT", 0, "sky_multiscatter_lut");
        m_Bindings.Multiscatter.TransmittanceLUT =
            ResolveSet0Binding(pkg.meta, "uTransmittanceLUT", 1, "sky_multiscatter_lut");
        m_Bindings.Multiscatter.Atmos =
            ResolveSet0Binding(pkg.meta, "uAtmos", 2, "sky_multiscatter_lut");

        DescriptorSetLayoutDesc sl{};
        sl.bindings = {
            {m_Bindings.Multiscatter.MultiscatterLUT, DescriptorType::StorageImage, 1, 0x20},
            {m_Bindings.Multiscatter.TransmittanceLUT, DescriptorType::CombinedImageSampler, 1, 0x20},
            {m_Bindings.Multiscatter.Atmos, DescriptorType::UniformBuffer, 1, 0x20}
        };
        for (auto& b : sl.bindings)
        {
            if (b.type == DescriptorType::StorageImage)
                b.storageTexelFormat = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
            if (b.type == DescriptorType::CombinedImageSampler)
                b.imageFilterableFloat = true;
        }
        m_MultiscatterPipe.type = PipelineType::Compute;
        m_MultiscatterPipe.computeShader = itCs->second;
        m_MultiscatterPipe.descriptorSetLayouts.push_back(sl);
        m_MultiscatterPipe.debugName = "Sky_Multiscatter_Pipe";
    }

    // Sky View LUT Compute
    {
        ShaderPackage pkg{};
        std::string err;
        if (!LoadShaderPkg("Shaders/sky_view_lut.shaderpkg", sourceKind, pkg, &err))
            return false;
        auto itCs = pkg.stageBytes.find("cs");
        if (itCs == pkg.stageBytes.end() || itCs->second.empty())
            return false;

        m_Bindings.SkyViewLut.SkyViewLUT =
            ResolveSet0Binding(pkg.meta, "oSkyViewLUT", 0, "sky_view_lut");
        m_Bindings.SkyViewLut.TransmittanceLUT =
            ResolveSet0Binding(pkg.meta, "uTransmittanceLUT", 1, "sky_view_lut");
        m_Bindings.SkyViewLut.Atmos = ResolveSet0Binding(pkg.meta, "uAtmos", 2, "sky_view_lut");
        m_Bindings.SkyViewLut.Sky = ResolveSet0Binding(pkg.meta, "uSky", 3, "sky_view_lut");
        m_Bindings.SkyViewLut.MultiscatterLUT =
            ResolveSet0Binding(pkg.meta, "uMultiscatterLUT", 4, "sky_view_lut");

        // The kernel's storage qualifier and the LUT's texture format change together: a kernel that
        // writes rgba16f into an RGBA32F image (or the reverse) is refused here, before any frame.
        const TextureFormat declared = DeclaredStorageFormat(pkg.meta, "oSkyViewLUT");
        if (declared != SkyViewLutFormat(sourceKind))
        {
            Logger::Log::Error("SkyRenderer: sky_view_lut declares its storage image as format {}, but "
                               "SkyRenderer::SkyViewLutFormat creates the LUT as {}. Change the kernel's layout "
                               "qualifier and the accessor together.",
                               ToString(declared), ToString(SkyViewLutFormat(sourceKind)));
            return false;
        }

        DescriptorSetLayoutDesc sl{};
        sl.bindings = {
            {m_Bindings.SkyViewLut.SkyViewLUT, DescriptorType::StorageImage, 1, 0x20},
            {m_Bindings.SkyViewLut.TransmittanceLUT, DescriptorType::CombinedImageSampler, 1, 0x20},
            {m_Bindings.SkyViewLut.Atmos, DescriptorType::UniformBuffer, 1, 0x20},
            {m_Bindings.SkyViewLut.Sky, DescriptorType::UniformBuffer, 1, 0x20},
            {m_Bindings.SkyViewLut.MultiscatterLUT, DescriptorType::CombinedImageSampler, 1, 0x20}
        };
        for (auto& b : sl.bindings)
        {
            if (b.type == DescriptorType::StorageImage)
                b.storageTexelFormat = static_cast<uint32_t>(SkyViewLutFormat(sourceKind));
            if (b.type == DescriptorType::CombinedImageSampler)
                b.imageFilterableFloat = true;
        }
        m_SkyViewLutPipe.type = PipelineType::Compute;
        m_SkyViewLutPipe.computeShader = itCs->second;
        m_SkyViewLutPipe.descriptorSetLayouts.push_back(sl);
        m_SkyViewLutPipe.debugName = "Sky_View_LUT_Pipe";
    }

    // Sky horizon ring mean compute (one workgroup per sky backdrop update)
    {
        ShaderPackage pkg{};
        std::string err;
        if (!LoadShaderPkg("Shaders/sky_horizon_mean.shaderpkg", sourceKind, pkg, &err))
            return false;
        auto itCs = pkg.stageBytes.find("cs");
        if (itCs == pkg.stageBytes.end() || itCs->second.empty())
            return false;

        auto& slots = m_Bindings.HorizonMean;
        slots.Mean = ResolveSet0Binding(pkg.meta, "oMean", 0, "sky_horizon_mean");
        slots.SkyBackdrop = ResolveSet0Binding(pkg.meta, "uSkyBackdrop", 1, "sky_horizon_mean");
        slots.Params = ResolveSet0Binding(pkg.meta, "uParams", 2, "sky_horizon_mean");

        DescriptorSetLayoutDesc sl{};
        sl.bindings = {
            {slots.Mean, DescriptorType::StorageBuffer, 1, kShaderStageCompute},
            {slots.SkyBackdrop, DescriptorType::CombinedImageSampler, 1, kShaderStageCompute},
            {slots.Params, DescriptorType::UniformBuffer, 1, kShaderStageCompute}
        };
        for (auto& b : sl.bindings)
            if (b.type == DescriptorType::CombinedImageSampler)
                b.imageFilterableFloat = true;
        ApplyMetaImageShapeToLayout(pkg.meta, sl);
        m_SkyHorizonMeanPipe = {};
        m_SkyHorizonMeanPipe.type = PipelineType::Compute;
        m_SkyHorizonMeanPipe.computeShader = itCs->second;
        m_SkyHorizonMeanPipe.descriptorSetLayouts.push_back(sl);
        m_SkyHorizonMeanPipe.debugName = "Sky_Horizon_Mean_Pipe";
        m_SkyHorizonMeanId = {};
    }

    // Sky irradiance table compute
    {
        ShaderPackage pkg{};
        std::string err;
        if (!LoadShaderPkg("Shaders/sky_irradiance_table.shaderpkg", sourceKind, pkg, &err))
            return false;
        auto itCs = pkg.stageBytes.find("cs");
        if (itCs == pkg.stageBytes.end() || itCs->second.empty())
            return false;

        auto& slots = m_Bindings.IrradianceTable;
        slots.Table = ResolveSet0Binding(pkg.meta, "oTable", 0, "sky_irradiance_table");
        slots.TransmittanceLUT = ResolveSet0Binding(pkg.meta, "uTransmittanceLUT", 1, "sky_irradiance_table");
        slots.Atmos = ResolveSet0Binding(pkg.meta, "uAtmos", 2, "sky_irradiance_table");
        slots.MultiscatterLUT = ResolveSet0Binding(pkg.meta, "uMultiscatterLUT", 4, "sky_irradiance_table");

        DescriptorSetLayoutDesc sl{};
        sl.bindings = {
            {slots.Table, DescriptorType::StorageBuffer, 1, 0x20},
            {slots.TransmittanceLUT, DescriptorType::CombinedImageSampler, 1, 0x20},
            {slots.Atmos, DescriptorType::UniformBuffer, 1, 0x20},
            {slots.MultiscatterLUT, DescriptorType::CombinedImageSampler, 1, 0x20}
        };
        for (auto& b : sl.bindings)
            if (b.type == DescriptorType::CombinedImageSampler)
                b.imageFilterableFloat = true;
        m_SkyIrradianceTablePipe.type = PipelineType::Compute;
        m_SkyIrradianceTablePipe.computeShader = itCs->second;
        m_SkyIrradianceTablePipe.descriptorSetLayouts.push_back(sl);
        m_SkyIrradianceTablePipe.debugName = "Sky_Irradiance_Table_Pipe";
    }

    if (!CreateSkyRenderPipeline("Shaders/sky_render.shaderpkg", false, m_SkyRender) ||
        !CreateStarBillboardPipeline("Shaders/sky_stars_billboard.shaderpkg", false, m_StarBillboard))
        return false;
    m_HasHeightFogPipelines =
        CreateSkyRenderPipeline("Shaders/sky_render_fog.shaderpkg", true, m_SkyRenderFog) &&
        CreateStarBillboardPipeline("Shaders/sky_stars_billboard_fog.shaderpkg", true, m_StarBillboardFog);
    if (!m_HasHeightFogPipelines)
        Logger::Log::Info("SkyRenderer: the height fog variants of the sky are not built here; the sky "
                          "draws without the height fog's sky fill");

    return true;
}

bool SkyRenderer::CreateSkyRenderPipeline(const char* packagePath, bool heightFog, SkyDrawPipeline& out)
{
    const ShaderSourceKind sourceKind = m_Device->PreferredShaderSource();
    ShaderPackage pkg{};
    std::string err;
    if (!LoadShaderPkg(packagePath, sourceKind, pkg, &err))
        return false;
    auto itVs = pkg.stageBytes.find("vs");
    auto itFs = pkg.stageBytes.find("fs");
    if (itVs == pkg.stageBytes.end() || itVs->second.empty() || itFs == pkg.stageBytes.end() || itFs->second.empty())
        return false;

    const char* name = heightFog ? "sky_render_fog" : "sky_render";
    auto& slots = m_Bindings.SkyRender;
    slots.Sky = ResolveSet0Binding(pkg.meta, "uSky", 0, name);
    slots.SkyViewLUT = ResolveSet0Binding(pkg.meta, "uSkyViewLUT", 1, name);
    slots.Atmos = ResolveSet0Binding(pkg.meta, "uAtmos", 2, name);
    slots.TransLUT = ResolveSet0Binding(pkg.meta, "uTransLUT", 3, name);
    slots.MoonFull = ResolveSet0Binding(pkg.meta, "uMoonFullTexture", 4, name);
    slots.Exposure = ResolveSet0Binding(pkg.meta, "uExposure", 5, name);

    DescriptorSetLayoutDesc sl{};
    sl.bindings = {
        {slots.Sky, DescriptorType::UniformBuffer, 1, 0x10},
        {slots.SkyViewLUT, DescriptorType::CombinedImageSampler, 1, 0x10},
        {slots.Atmos, DescriptorType::UniformBuffer, 1, 0x10},
        {slots.TransLUT, DescriptorType::CombinedImageSampler, 1, 0x10},
        {slots.MoonFull, DescriptorType::CombinedImageSampler, 1, 0x10},
        {slots.Exposure, DescriptorType::StorageBuffer, 1, 0x10},
    };
    if (heightFog)
    {
        slots.ViewParams = ResolveSet0Binding(pkg.meta, "ViewParams", 6, name);
        slots.HeightFog = ResolveSet0Binding(pkg.meta, "HeightFogParams", 7, name);
        slots.HeightFogBackdrop = ResolveSet0Binding(pkg.meta, "uHeightFogBackdrop", 8, name);
        sl.bindings.push_back({slots.ViewParams, DescriptorType::UniformBuffer, 1, 0x10});
        sl.bindings.push_back({slots.HeightFog, DescriptorType::UniformBuffer, 1, 0x10});
        sl.bindings.push_back({slots.HeightFogBackdrop, DescriptorType::CombinedImageSampler, 1, 0x10});
    }
    // Each storage buffer's access class and each image's shape come from the shader's
    // reflection: WebGPU bakes both into the layout and refuses a pipeline that disagrees.
    ApplyMetaImageShapeToLayout(pkg.meta, sl);
    out.Pipe = {};
    out.Pipe.type = PipelineType::Graphics;
    out.Pipe.vertexShader = itVs->second;
    out.Pipe.pixelShader = itFs->second;
    out.Pipe.descriptorSetLayouts.push_back(sl);
    out.SetDesc = {};
    out.SetDesc.layout = sl;
    out.SetDesc.layout.debugName = heightFog ? "Sky.SkyRenderFog" : "Sky.SkyRender";
    out.SetDesc.transient = true;
    out.SetDesc.debugName = heightFog ? "Sky.SkyRenderFog.Set0" : "Sky.SkyRender.Set0";
    out.Pipe.debugName = heightFog ? "Sky_RenderFog_Pipe" : "Sky_Render_Pipe";

    out.Pipe.rasterizationSamples = 1;
    out.Pipe.EnableDepthTest(false);
    out.Pipe.SetCullingMode(CullModeFlagBits::None);
    out.Pipe.AddDynamicState(DynamicState::Viewport);
    out.Pipe.AddDynamicState(DynamicState::Scissor);
    out.Id = {};
    return true;
}

bool SkyRenderer::CreateStarBillboardPipeline(const char* packagePath, bool heightFog, SkyDrawPipeline& out)
{
    const ShaderSourceKind sourceKind = m_Device->PreferredShaderSource();
    ShaderPackage pkg{};
    std::string err;
    if (!LoadShaderPkg(packagePath, sourceKind, pkg, &err))
        return false;
    auto itVs = pkg.stageBytes.find("vs");
    auto itFs = pkg.stageBytes.find("fs");
    if (itVs == pkg.stageBytes.end() || itVs->second.empty() ||
        itFs == pkg.stageBytes.end() || itFs->second.empty())
        return false;

    const char* name = heightFog ? "sky_stars_billboard_fog" : "sky_stars_billboard";
    auto& slots = m_Bindings.StarBillboard;
    slots.Stars = ResolveSet0Binding(pkg.meta, "sb", 0, name);
    slots.Sky = ResolveSet0Binding(pkg.meta, "uSky", 1, name);
    slots.Exposure = ResolveSet0Binding(pkg.meta, "uExposure", 2, name);
    slots.SkyViewLUT = ResolveSet0Binding(pkg.meta, "uSkyViewLUT", 3, name);
    slots.Atmos = ResolveSet0Binding(pkg.meta, "uAtmos", 4, name);
    slots.TransLUT = ResolveSet0Binding(pkg.meta, "uTransLUT", 5, name);
    slots.Compensation = ResolveSet0Binding(pkg.meta, "uCompensation", 6, name);

    constexpr uint32_t kVertFrag = kShaderStageVertex | kShaderStageFragment;
    DescriptorSetLayoutDesc sl{};
    sl.bindings = {
        {slots.Stars, DescriptorType::StorageBuffer, 1, kVertFrag},
        {slots.Sky, DescriptorType::UniformBuffer, 1, kVertFrag},
        {slots.Exposure, DescriptorType::StorageBuffer, 1, kShaderStageFragment},
        {slots.SkyViewLUT, DescriptorType::CombinedImageSampler, 1, kShaderStageVertex},
        {slots.Atmos, DescriptorType::UniformBuffer, 1, kShaderStageVertex},
        {slots.TransLUT, DescriptorType::CombinedImageSampler, 1, kShaderStageVertex},
        {slots.Compensation, DescriptorType::StorageBuffer, 1, kShaderStageFragment}
    };
    if (heightFog)
    {
        slots.HeightFog = ResolveSet0Binding(pkg.meta, "HeightFogParams", 7, name);
        sl.bindings.push_back({slots.HeightFog, DescriptorType::UniformBuffer, 1, kShaderStageVertex});
    }
    ApplyMetaImageShapeToLayout(pkg.meta, sl);
    out.Pipe = {};
    out.Pipe.type = PipelineType::Graphics;
    out.Pipe.vertexShader = itVs->second;
    out.Pipe.pixelShader = itFs->second;
    out.Pipe.descriptorSetLayouts.push_back(sl);
    out.SetDesc = {};
    out.SetDesc.layout = sl;
    out.SetDesc.layout.debugName = heightFog ? "Sky.StarBillboardFog" : "Sky.StarBillboard";
    out.SetDesc.transient = true;
    out.SetDesc.debugName = heightFog ? "Sky.StarBillboardFog.Set0" : "Sky.StarBillboard.Set0";
    out.Pipe.debugName = heightFog ? "Sky_StarBillboardFog_Pipe" : "Sky_StarBillboard_Pipe";

    out.Pipe.rasterizationSamples = 1;
    out.Pipe.EnableDepthTest(false);
    out.Pipe.SetCullingMode(CullModeFlagBits::None);
    // Additive into scene colour.
    out.Pipe.EnableBlending(true, BlendFactor::One, BlendFactor::One);
    out.Pipe.AddDynamicState(DynamicState::Viewport);
    out.Pipe.AddDynamicState(DynamicState::Scissor);
    out.Id = {};
    return true;
}

void SkyRenderer::GenerateStarCatalog()
{
    // Any star field the renderer draws holds its stars brightest first (BuildStarField's contract;
    // a catalog loaded from data sorts to it), so a limiting magnitude draws a prefix.
    const std::vector<StarInstanceGPU> stars = BuildStarField();
    m_StarCount = static_cast<uint32_t>(stars.size());
    m_StarMagnitudes.resize(stars.size());
    for (size_t i = 0; i < stars.size(); ++i)
        m_StarMagnitudes[i] = stars[i].dirAndMagnitude[3];
    assert(std::is_sorted(m_StarMagnitudes.begin(), m_StarMagnitudes.end()));

    BufferDesc bd{};
    bd.size = m_StarCount * sizeof(StarInstanceGPU);
    bd.usage = static_cast<uint32_t>(BufferUsage::Storage);
    bd.memoryUsage = BufferMemoryUsage::Upload;
    bd.flags = BufferCreateFlags::PersistentlyMapped;
    bd.debugName = "Sky_StarCatalog_SSBO";
    m_StarSSBO = m_Device->CreateBuffer(bd);

    void* mapped = m_Device->MapBuffer(m_StarSSBO);
    if (mapped)
    {
        std::memcpy(mapped, stars.data(), m_StarCount * sizeof(StarInstanceGPU));
        m_Device->UnmapBuffer(m_StarSSBO);
    }
}

uint32_t SkyRenderer::GetStarInstanceCount(float limitingMagnitude) const
{
    constexpr float kLimitFade = 0.25f;
    const auto end = std::upper_bound(m_StarMagnitudes.begin(), m_StarMagnitudes.end(), limitingMagnitude + kLimitFade);
    return static_cast<uint32_t>(end - m_StarMagnitudes.begin());
}

void SkyRenderer::Update(const SkySettings& settings, const SkySystemState& state)
{
    m_Settings = settings;
    m_State = state;
}

void SkyRenderer::SetCamera(const CameraState& camera)
{
    m_Camera = camera;
}

// Earth's atmosphere with an authorable aerosol model: Hillaire 2020's Rayleigh and ozone profiles
// (table 1, after Bruneton's reference) paired with exponential Mie aerosol driven by optical depth
// at 550 nm, Angstrom wavelength exponent, and single-scattering albedo (SkyAerosol.h). Per-meter
// coefficients at sea level, scale heights in meters, ozone as a tent between 10 and 40 km.
// On a planet the heights scale by the atmosphere's height over Earth's and the coefficients by its
// inverse, so every column's optical depth is Earth's. On the flat planet the scale is exactly 1.
void SkyRenderer::FillAtmosphere(AtmosphereParametersGPU& atmo, const SkyPlanet& planet, const SkyAerosol& aerosol)
{
    const float scale = planet.AtmosphereScale();
    atmo.planetRadius = planet.Radius;
    atmo.atmosphereRadius = planet.Radius + planet.AtmosphereHeight;
    // The atmosphere's frame on the GPU is the fp32 world: the center rounds once.
    atmo.planetCenter = planet.Center - Mathematics::WorldPosition{};
    atmo.planetCenterStd140Pad = 0.0f;
    atmo.rayleighScaleHeight = 8000.0f * scale;
    atmo.mieScaleHeight = SkyAerosol::kMieScaleHeightMeters * scale;
    atmo.betaRayleigh[0] = 5.802e-6f / scale;
    atmo.betaRayleigh[1] = 13.558e-6f / scale;
    atmo.betaRayleigh[2] = 33.100e-6f / scale;
    // Mie extinction ext_550 = AOD / 1200 m scaled across (680, 550, 440) nm by (lambda / 550)^(-alpha),
    // split into scattering (omega_0) and absorption (1 - omega_0). CrispDay emits the exact shipped
    // sea-level literals so default scenes match bit-for-bit.
    if (aerosol == SkyAerosol::CrispDay())
    {
        atmo.betaMie[0] = 3.20463e-5f / scale;
        atmo.betaMie[1] = 4.5e-5f / scale;
        atmo.betaMie[2] = 6.43085e-5f / scale;
        atmo.mieAbsorption[0] = 3.56071e-6f / scale;
        atmo.mieAbsorption[1] = 5.0e-6f / scale;
        atmo.mieAbsorption[2] = 7.14539e-6f / scale;
    }
    else
    {
        assert(std::isfinite(aerosol.AngstromExponent));
        assert(aerosol.SingleScatteringAlbedo == SkyAerosol::kSingleScatteringAlbedo);
        const double aod = static_cast<double>(SanitisedAerosolOpticalDepth(aerosol.OpticalDepth550));
        const double alpha = static_cast<double>(aerosol.AngstromExponent);
        constexpr double omega0 = 0.9;
        const double ext550 = aod / static_cast<double>(SkyAerosol::kMieScaleHeightMeters);
        const auto fillChannel = [&](int c, double wavelengthNm)
        {
            const double ext = ext550 * std::pow(wavelengthNm / 550.0, -alpha);
            atmo.betaMie[c] = static_cast<float>(ext * omega0) / scale;
            atmo.mieAbsorption[c] = static_cast<float>(ext * (1.0 - omega0)) / scale;
        };
        fillChannel(0, 680.0);
        fillChannel(1, 550.0);
        fillChannel(2, 440.0);
    }
    // Ozone per linear-sRGB channel. The paper samples the cross section at 680, 550 and 440 nm
    // (0.650, 1.881, 0.085)e-6, but the Chappuis band peaks at 600 nm, between the red and green
    // samples, so that under-weights red and turns the twilight zenith violet. These are the same
    // data (300 Dobson units, Serdyuchenko 233 K cross sections, the solar spectrum) integrated
    // against the CIE 1931 functions and the sRGB primaries: what each channel of the sun loses
    // through the zenith column. From the zenith column to the horizon path red moves 0.9 % and
    // green 2.6 %; blue stays within -0.03..0.05e-6, so it is 0.
    atmo.ozoneAbsorption[0] = 2.480e-6f / scale;
    atmo.ozoneAbsorption[1] = 1.795e-6f / scale;
    atmo.ozoneAbsorption[2] = 0.0f;
    atmo.ozoneCenterHeight = 25.0e3f * scale;
    atmo.ozoneHalfWidth = 15.0e3f * scale;
    atmo.groundAlbedo[0] = kDefaultGroundAlbedo;
    atmo.groundAlbedo[1] = kDefaultGroundAlbedo;
    atmo.groundAlbedo[2] = kDefaultGroundAlbedo;
    atmo.groundBrightness = 0.8f;
    atmo.groundNightColor[0] = 0.025f;
    atmo.groundNightColor[1] = 0.025f;
    atmo.groundNightColor[2] = 0.035f;
    atmo.groundNightColorStd140Pad = 0.0f;
    atmo.groundHorizonColor[0] = 0.04f;
    atmo.groundHorizonColor[1] = 0.05f;
    atmo.groundHorizonColor[2] = 0.07f;
    atmo.groundHorizonColorStd140Pad = 0.0f;
    // sRGB #020305 (scene-linear).
    atmo.groundHorizonNightColor[0] = 0.000607054f;
    atmo.groundHorizonNightColor[1] = 0.000910581f;
    atmo.groundHorizonNightColor[2] = 0.001517635f;
    atmo.nightSkyHorizonColor[0] = 0.12f;
    atmo.nightSkyHorizonColor[1] = 0.035f;
    atmo.nightSkyHorizonColor[2] = 0.19f;
    atmo.nightSkyHorizonColorStd140Pad = 0.0f;
    atmo.groundHorizonDayCosWidth = 0.035f;
    atmo.groundHorizonNightCosWidth = 0.035f;
    atmo.belowHorizonBlendSharpness = 2.0f;
    atmo.belowHorizonDarkness = 1.0f;
    atmo.belowHorizonDarkPadding[0] = 0.0f;
    atmo.belowHorizonDarkPadding[1] = 0.0f;
    atmo.belowHorizonDarkColorStd140PrePad[0] = 0.0f;
    atmo.belowHorizonDarkColorStd140PrePad[1] = 0.0f;
    atmo.belowHorizonDarkColorStd140PrePad[2] = 0.0f;
    atmo.belowHorizonDarkColor[0] = 0.02f;
    atmo.belowHorizonDarkColor[1] = 0.02f;
    atmo.belowHorizonDarkColor[2] = 0.025f;
    atmo.belowHorizonMode = static_cast<uint32_t>(SkyBelowHorizonMode::ContinueHorizon);
    atmo.groundHazeStrength = 1.0f;
}

uint32_t SkyRenderer::GetFrameSlot(IDevice* device) const
{
    return device->GetFrameIndex() % m_FramesInFlight;
}

ComputePipelineId SkyRenderer::EnsureTransmittanceId(IDevice& device)
{
    if (!m_TransmittanceId.IsValid())
    {
        m_TransmittancePipe.debugName = "Sky_Transmittance_Pipe";
        m_TransmittanceId = PipelineDescTranslator::InternCompute(device, m_TransmittancePipe);
    }
    return m_TransmittanceId;
}

ComputePipelineId SkyRenderer::EnsureMultiscatterId(IDevice& device)
{
    if (!m_MultiscatterId.IsValid())
    {
        m_MultiscatterPipe.debugName = "Sky_Multiscatter_Pipe";
        m_MultiscatterId = PipelineDescTranslator::InternCompute(device, m_MultiscatterPipe);
    }
    return m_MultiscatterId;
}

ComputePipelineId SkyRenderer::EnsureSkyViewLutId(IDevice& device)
{
    if (!m_SkyViewLutId.IsValid())
    {
        m_SkyViewLutPipe.debugName = "Sky_View_LUT_Pipe";
        m_SkyViewLutId = PipelineDescTranslator::InternCompute(device, m_SkyViewLutPipe);
    }
    return m_SkyViewLutId;
}

ComputePipelineId SkyRenderer::EnsureSkyHorizonMeanId(IDevice& device)
{
    if (!m_SkyHorizonMeanId.IsValid())
    {
        m_SkyHorizonMeanPipe.debugName = "Sky_Horizon_Mean_Pipe";
        m_SkyHorizonMeanId = PipelineDescTranslator::InternCompute(device, m_SkyHorizonMeanPipe);
    }
    return m_SkyHorizonMeanId;
}

ComputePipelineId SkyRenderer::EnsureSkyIrradianceTableId(IDevice& device)
{
    if (!m_SkyIrradianceTableId.IsValid())
        m_SkyIrradianceTableId = PipelineDescTranslator::InternCompute(device, m_SkyIrradianceTablePipe);
    return m_SkyIrradianceTableId;
}

BufferHandle SkyRenderer::BeginSkyIrradianceTableWrite(const RenderGraph::RGFrame& frame, uint64_t atmosphereDigest)
{
    if (!m_Device)
        return {};
    if (!m_SkyIrradianceTableRing.IsInitialized())
    {
        BufferDesc bd{};
        bd.size = kSkyIrradianceTableCells * sizeof(Mathematics::Vector4);
        bd.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferDst);
        bd.memoryUsage = BufferMemoryUsage::Readback;
        bd.flags = BufferCreateFlags::PersistentlyMapped;
        bd.debugName = "Sky_Irradiance_Table.Readback";
        // Frames in flight + 2: a reused slot's previous write has always retired (RGReadbackRing).
        if (!m_SkyIrradianceTableRing.Init(m_Device, bd, std::max(1u, m_Device->GetFramesInFlight()) + 2u))
            return {};
    }
    const BufferHandle slot =
        m_SkyIrradianceTableRing.BeginWrite(frame, SkyIrradianceTableSlotTag{atmosphereDigest,
                                                                              m_SkyIrradianceTableBegunSequence + 1u});
    if (slot.IsValid())
    {
        ++m_SkyIrradianceTableBegunSequence;
        m_SkyIrradianceTableBegunSlot = slot;
    }
    return slot;
}

void SkyRenderer::FinishSkyIrradianceTableWrite(CommandList* commandList, BufferHandle slot, uint64_t atmosphereDigest)
{
    m_SkyIrradianceTableRing.RecordResolve(commandList, slot);
    if (slot == m_SkyIrradianceTableBegunSlot)
        m_SkyIrradianceTableFinishedSequence = m_SkyIrradianceTableBegunSequence;
    m_SkyIrradianceTableDigest = atmosphereDigest;
    m_SkyIrradianceTableDispatched = true;
    ++m_SkyIrradianceTableDispatchCount;
}

void SkyRenderer::PollSkyIrradianceTable()
{
    if (!m_Device || !m_SkyIrradianceTableRing.IsInitialized())
        return;
    SkyIrradianceTableSlotTag tag{};
    const void* mapped = m_SkyIrradianceTableRing.MapNewestReady(m_Device, &tag);
    if (!mapped)
        return;
    if (tag.Sequence != m_SkyIrradianceTableFinishedSequence)
    {
        m_SkyIrradianceTableRing.Unmap(m_Device);
        return; // no dispatch wrote this slot
    }
    // Each cell is vec4(E.rgb, sun cosine), std430.
    std::array<Mathematics::Vector4, kSkyIrradianceTableCells> cells{};
    std::memcpy(cells.data(), mapped, sizeof(cells));
    m_SkyIrradianceTableRing.Unmap(m_Device);
    SkyIrradianceTable table{};
    for (uint32_t i = 0; i < kSkyIrradianceTableCells; ++i)
    {
        const Mathematics::Vector4& cell = cells[i];
        for (const float channel : {cell.x, cell.y, cell.z})
        {
            if (!std::isfinite(channel) || channel < 0.0f)
                return; // a broken dispatch keeps the previous reading
        }
        table[i] = ColorLinear(cell.x, cell.y, cell.z);
    }
    m_SkyIrradianceTable = table;
    m_SkyIrradianceTableReadingDigest = tag.AtmosphereDigest;
    m_HasSkyIrradianceTable = true;
}

void SkyRenderer::OnFrameSubmitted(const RenderGraph::RGFrame& frame, const IDevice::GpuSyncToken& token)
{
    m_SkyIrradianceTableRing.OnFrameSubmitted(frame, token);
}

void SkyRenderer::OnFrameStreamRetired(const RenderGraph::RGFrame& frame)
{
    m_SkyIrradianceTableRing.OnFrameStreamRetired(frame);
}

GraphicsPipelineId SkyRenderer::EnsureDrawPipelineId(IDevice& device, SkyDrawPipeline& pipeline)
{
    if (!pipeline.Id.IsValid())
        pipeline.Id = PipelineDescTranslator::InternGraphics(device, pipeline.Pipe);
    return pipeline.Id;
}

GraphicsPipelineId SkyRenderer::EnsureStarBillboardId(IDevice& device, bool heightFog)
{
    assert((!heightFog || m_HasHeightFogPipelines) && "the stars' height fog variant was not built");
    return EnsureDrawPipelineId(device, heightFog ? m_StarBillboardFog : m_StarBillboard);
}

GraphicsPipelineId SkyRenderer::EnsureSkyRenderId(IDevice& device, bool heightFog)
{
    assert((!heightFog || m_HasHeightFogPipelines) && "the sky's height fog variant was not built");
    return EnsureDrawPipelineId(device, heightFog ? m_SkyRenderFog : m_SkyRender);
}

} // namespace Rendering
} // namespace GameEngine
