#include "Engine/Rendering/SunGlareRenderFeature.h"

#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/SunGlareReport.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineDescTranslator.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/Sky/SkySettings.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Engine::Renderer
{

using namespace ::GameEngine::Rendering;

namespace
{
constexpr uint32_t kVertexStage = kShaderStageVertex;
constexpr uint32_t kFragmentStage = kShaderStageFragment;

// A set-0 binding index from a package's reflected meta, by name, so a layout edit in a shader
// stays in lockstep with the C++ binds. Only the INDEX is taken from reflection; the
// descriptor type stays explicit. A uniform or storage block reflects under its INSTANCE
// name ("ViewParams", "uCasters"), not its block name.
uint32_t ResolveSet0Binding(const ShaderPackage& package, const char* name, uint32_t fallback)
{
    for (const auto& setMeta : package.meta.Sets)
    {
        if (setMeta.Set != 0)
            continue;
        for (const auto& b : setMeta.Bindings)
            if (b.Name == name)
                return b.Binding;
        break;
    }
    Logger::Log::Warning("SunGlareRenderFeature: failed to resolve set0 binding '{}' from "
                         "reflection; falling back to literal {}",
                         name, fallback);
    return fallback;
}

// The set-0 layout from a package's reflection, so the image shapes (depth array, multisampled probe, filtered
// LUT) match what the shader declares; WebGPU bakes those into the bind group layout.
DescriptorSetLayoutDesc LayoutFromMeta(const ShaderPackage& package, const char* name)
{
    DescriptorSetLayoutDesc layout{};
    for (const auto& setMeta : package.meta.Sets)
    {
        if (setMeta.Set != 0)
            continue;
        MaterialBuilder::FillSetLayout(setMeta, layout);
        break;
    }
    // The meta strings die with the package; the layout outlives it.
    for (DescriptorBinding& b : layout.bindings)
        b.debugName = nullptr;
    layout.debugName = name;
    return layout;
}
} // namespace

bool SunGlareRenderFeature::Initialize(IDevice* device)
{
    if (m_Initialized)
        return true;
    if (!device || m_InitializeFailed)
        return false;
    m_Device = device;

    ShaderPackage pkg{};
    std::string loadErr;
    if (!LoadShaderPkg("Shaders/sun_glare.shaderpkg", device->PreferredShaderSource(), pkg, &loadErr))
    {
        Logger::Log::Warning("SunGlareRenderFeature: failed to load shaderpkg: {}", loadErr);
        m_InitializeFailed = true;
        return false;
    }
    auto vs = pkg.stageBytes.find("vs");
    auto fsIt = pkg.stageBytes.find("fs");
    if (vs == pkg.stageBytes.end() || fsIt == pkg.stageBytes.end() || vs->second.empty() ||
        fsIt->second.empty())
    {
        Logger::Log::Warning("SunGlareRenderFeature: shaderpkg missing vs/fs stage bytes.");
        m_InitializeFailed = true;
        return false;
    }

    // The multisampled variant: the same fragment stage with a sampler2DMS depth probe in the
    // vertex stage. Its absence is a warning rather than a failure — the single-sample
    // pipeline covers every MSAA-off view, and the node leaves the pass undeclared on an MSAA
    // view rather than binding a multisampled image to a sampler2D, which is undefined.
    ShaderPackage pkgMS{};
    std::string loadErrMS;
    const std::vector<uint8_t>* vsMS = nullptr;
    if (LoadShaderPkg("Shaders/sun_glare_ms.shaderpkg", device->PreferredShaderSource(), pkgMS, &loadErrMS))
    {
        const auto it = pkgMS.stageBytes.find("vs");
        if (it != pkgMS.stageBytes.end() && !it->second.empty())
            vsMS = &it->second;
    }
    if (!vsMS)
    {
        Logger::Log::Warning("SunGlareRenderFeature: multisampled variant unavailable ({}); the "
                             "glare will be skipped on MSAA views.",
                             loadErrMS.empty() ? "missing vs stage bytes" : loadErrMS);
    }

    m_TransmittanceBinding = ResolveSet0Binding(pkg, "uTransLUT", 0u);
    m_DepthBinding = ResolveSet0Binding(pkg, "uSceneDepth", 1u);
    m_ViewParamsBinding = ResolveSet0Binding(pkg, "ViewParams", 2u);
    m_CastersBinding = ResolveSet0Binding(pkg, "uCasters", 3u);
    m_ExposureBinding = ResolveSet0Binding(pkg, "uExposure", 5u);

    m_SetDesc.layout = LayoutFromMeta(pkg, "SunGlare.Set0");

    m_Pipeline = {};
    m_Pipeline.type = PipelineType::Graphics;
    m_Pipeline.vertexShader = vs->second;
    m_Pipeline.pixelShader = fsIt->second;
    m_Pipeline.rasterizationSamples = 1;
    m_Pipeline.EnableDepthTest(false);
    m_Pipeline.SetCullingMode(CullModeFlagBits::None);
    m_Pipeline.pushConstantSize = sizeof(SunGlarePushConstants);
    m_Pipeline.pushConstantStagesMask = kVertexStage | kFragmentStage;
    // Veiling glare is light ADDED to the image by the optics, so the target's own contents
    // survive underneath it. Alpha is left alone (source alpha is 0).
    m_Pipeline.EnableBlending(true, BlendFactor::One, BlendFactor::One);
    auto& blend = m_Pipeline.colorBlendState.attachments[0];
    blend.srcAlphaBlendFactor = BlendFactor::Zero;
    blend.dstAlphaBlendFactor = BlendFactor::One;
    m_Pipeline.AddDynamicState(DynamicState::Viewport);
    m_Pipeline.AddDynamicState(DynamicState::Scissor);
    m_Pipeline.descriptorSetLayouts.push_back(m_SetDesc.layout);
    m_Pipeline.debugName = "SunGlare";

    m_PipelineId = PipelineDescTranslator::InternGraphics(*device, m_Pipeline);
    if (!m_PipelineId.IsValid())
    {
        Logger::Log::Warning("SunGlareRenderFeature: failed to intern pipeline.");
        m_InitializeFailed = true;
        return false;
    }

    if (vsMS)
    {
        m_SetDescMS.layout = LayoutFromMeta(pkgMS, "SunGlare.Set0.MS");
        PipelineDesc msDesc = m_Pipeline;
        msDesc.vertexShader = *vsMS;
        msDesc.descriptorSetLayouts = {m_SetDescMS.layout};
        msDesc.debugName = "SunGlare.MS";
        m_PipelineIdMS = PipelineDescTranslator::InternGraphics(*device, msDesc);
        if (!m_PipelineIdMS.IsValid())
            Logger::Log::Warning("SunGlareRenderFeature: failed to intern the multisampled "
                                 "pipeline; the glare will be skipped on MSAA views.");
    }

    InitializeCastersPipeline(*device);

    // Linear CLAMP, and the clamp is the load-bearing half: the transmittance LUT's u axis
    // is the ray's zenith cosine, so a repeating address mode would wrap a sun near the
    // horizon onto the opposite horizon's optical depth. The depth probe ignores the filter
    // entirely (texelFetch).
    m_Sampler = device->CreateSampler(SamplerDesc::MaterialLinearClamp("SunGlare_Sampler"));
    if (!m_Sampler.IsValid())
    {
        m_InitializeFailed = true;
        return false;
    }

    // The cascades are sampled through a COMPARISON sampler: sampler2DArrayShadow returns the
    // depth-test result, and the hardware's 2x2 bilinear blend of four binary compares is what
    // makes the visibility continuous rather than a per-texel step.
    m_ShadowSampler = device->CreateSampler(SamplerDesc::ShadowComparePCF("SunGlare_ShadowPCF"));
    if (!m_ShadowSampler.IsValid())
    {
        m_InitializeFailed = true;
        return false;
    }

    m_Initialized = true;
    return true;
}

SunGlareCastersPushConstants SunGlareRenderFeature::MakeCastersPushConstants(const CameraData& camera,
                                                                             const Mathematics::Vector3& sunDir,
                                                                             float discRadius)
{
    // The cascade matrices take positions relative to the view's render origin.
    const Mathematics::Vector3 eye = CameraEyeRelativeToOrigin(camera);
    SunGlareCastersPushConstants pc{};
    pc.Eye = Mathematics::Vector4(eye.x, eye.y, eye.z, 0.0f);
    pc.SunDirRadius = Mathematics::Vector4(sunDir.x, sunDir.y, sunDir.z, discRadius);
    return pc;
}

// The cascade term's one-workgroup pass. Its absence is a warning rather than a failure: the
// glare still runs on the screen probe and the skyline, and the node tells the vertex stage
// so through Horizon[3].
void SunGlareRenderFeature::InitializeCastersPipeline(IDevice& device)
{
    ShaderPackage pkg{};
    std::string loadErr;
    if (!LoadShaderPkg("Shaders/sun_glare_casters.shaderpkg", device.PreferredShaderSource(), pkg,
                       &loadErr))
    {
        Logger::Log::Warning("SunGlareRenderFeature: the cascade term is unavailable, failed to "
                             "load sun_glare_casters.shaderpkg: {}",
                             loadErr);
        return;
    }
    auto cs = pkg.stageBytes.find("cs");
    if (cs == pkg.stageBytes.end() || cs->second.empty())
    {
        Logger::Log::Warning("SunGlareRenderFeature: the cascade term is unavailable, "
                             "sun_glare_casters.shaderpkg has no cs stage bytes.");
        return;
    }
    m_CastersShadowArrayBinding = ResolveSet0Binding(pkg, "uShadowMapArray", 0u);
    m_CastersShadowDataBinding = ResolveSet0Binding(pkg, "ShadowData", 1u);
    m_CastersOutputBinding = ResolveSet0Binding(pkg, "uCasters", 2u);

    ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(cs->second));
    cd.DebugName = "SunGlare.Casters";
    std::string err;
    const auto keepSet0 = [this](uint32_t setIndex, DescriptorSetLayoutDesc& dsl) {
        if (setIndex == 0)
            m_CastersSetDesc.layout = dsl;
    };
    if (!MaterialHelper::ApplyShaderMetaToComputeDesc(device, pkg.meta, cd,
                                                      MaterialBuilder::MergeMode::Auto, {true, 128},
                                                      keepSet0, &err))
    {
        Logger::Log::Warning("SunGlareRenderFeature: the cascade term is unavailable: {}", err);
        return;
    }
    for (DescriptorBinding& b : m_CastersSetDesc.layout.bindings)
        b.debugName = nullptr;
    m_CastersSetDesc.layout.debugName = "SunGlare.Casters.Set0";
    m_CastersPipelineId = device.InternComputePipeline(cd);
    if (!m_CastersPipelineId.IsValid())
        Logger::Log::Warning("SunGlareRenderFeature: the cascade term is unavailable, failed to "
                             "intern the sun_glare_casters pipeline.");
}

void SunGlareRenderFeature::SetSkylines(const ViewSkyline* entries, size_t count)
{
    m_Skyline.assign(entries, entries + count);
}

float SunGlareRenderFeature::GetSkylineVisibility(uint32_t viewId, const Mathematics::Vector3& sunDir) const
{
    const auto entry = std::find_if(m_Skyline.begin(), m_Skyline.end(),
                                    [viewId](const ViewSkyline& e) { return e.ViewId == viewId; });
    // Written as !(a > b) so that a NaN tangent also reads as no skyline.
    if (entry == m_Skyline.end() || !(entry->Tangent > kNoSkyline))
        return 1.0f;

    // Both sides as tangents of the elevation above the horizontal. sunDir is a unit vector, so its
    // Y is the sine of the sun's elevation and its horizontal length is the cosine.
    const float sunHoriz = std::sqrt(std::max(sunDir.x * sunDir.x + sunDir.z * sunDir.z, 1e-12f));
    const float sunTangent = sunDir.y / sunHoriz;
    const float radiusTangent = kSunAngularRadiusRad; // tan(r) == r at this size
    return Math::SmoothStep(entry->Tangent - radiusTangent, entry->Tangent + radiusTangent, sunTangent);
}

std::shared_ptr<SunGlareReport> SunGlareRenderFeature::OpenReport()
{
    if (std::shared_ptr<SunGlareReport> open = m_Report.lock(); open && !open->Closed)
        return open;
    auto report = std::make_shared<SunGlareReport>();
    m_Report = report;
    return report;
}

SunGlareViewReport* SunGlareRenderFeature::BeginViewReport(uint32_t viewId)
{
    if (m_Report.expired())
        return nullptr;
    const std::shared_ptr<SunGlareReport> report = m_Report.lock();
    if (!report || report->Closed)
        return nullptr;
    for (const SunGlareViewReport& entry : report->Views)
        if (entry.ViewId == viewId)
            return nullptr;
    SunGlareViewReport& entry = report->Views.emplace_back();
    entry.ViewId = viewId;
    return &entry;
}

GraphicsPipelineId SunGlareRenderFeature::GetReportPipelineId(uint32_t sampleCount)
{
    if (!m_Initialized)
        return {};
    if (!m_ReportPipelinesLoaded)
    {
        m_ReportPipelinesLoaded = true;
        m_ReportPipelineId = InternReportPipeline("Shaders/sun_glare_report.shaderpkg", "SunGlare.Report", m_ReportLayout);
        m_ReportPipelineIdMS =
            InternReportPipeline("Shaders/sun_glare_report_ms.shaderpkg", "SunGlare.Report.MS", m_ReportLayoutMS);
    }
    return sampleCount > 1u ? m_ReportPipelineIdMS : m_ReportPipelineId;
}

// The report's packages hold the glare's vertex stages as they ship (the same compiled modules) and a fragment
// stage that writes the stage's flat values. One texel for each draw: no depth, no blend.
GraphicsPipelineId SunGlareRenderFeature::InternReportPipeline(const char* packagePath, const char* name,
                                                               DescriptorSetLayoutDesc& outLayout)
{
    ShaderPackage pkg{};
    std::string loadErr;
    if (!LoadShaderPkg(packagePath, m_Device->PreferredShaderSource(), pkg, &loadErr))
    {
        Logger::Log::Warning("SunGlareRenderFeature: the report is unavailable, failed to load {}: {}", packagePath,
                             loadErr);
        return {};
    }
    const auto vs = pkg.stageBytes.find("vs");
    const auto fs = pkg.stageBytes.find("fs");
    if (vs == pkg.stageBytes.end() || fs == pkg.stageBytes.end() || vs->second.empty() || fs->second.empty())
    {
        Logger::Log::Warning("SunGlareRenderFeature: the report is unavailable, {} has no vs/fs stage bytes.",
                             packagePath);
        return {};
    }
    outLayout = LayoutFromMeta(pkg, name);

    PipelineDesc desc{};
    desc.type = PipelineType::Graphics;
    desc.vertexShader = vs->second;
    desc.pixelShader = fs->second;
    desc.rasterizationSamples = 1;
    desc.EnableDepthTest(false);
    desc.SetCullingMode(CullModeFlagBits::None);
    desc.pushConstantSize = sizeof(SunGlarePushConstants);
    desc.pushConstantStagesMask = kVertexStage;
    desc.EnableBlending(false);
    desc.AddDynamicState(DynamicState::Viewport);
    desc.AddDynamicState(DynamicState::Scissor);
    desc.descriptorSetLayouts.push_back(outLayout);
    desc.debugName = name;
    const GraphicsPipelineId id = PipelineDescTranslator::InternGraphics(*m_Device, desc);
    if (!id.IsValid())
        Logger::Log::Warning("SunGlareRenderFeature: the report is unavailable, failed to intern {}.", name);
    return id;
}

void SunGlareRenderFeature::OnDeviceRebuilt(IDevice* device)
{
    if (!device || !m_Initialized)
        return;
    m_Device = device;
    // The sampler is created eagerly in Initialize, whose m_Initialized guard means it will
    // not recreate it; do so here. The interned pipeline self-heals via warm recompile.
    m_Sampler = device->CreateSampler(SamplerDesc::MaterialLinearClamp("SunGlare_Sampler"));
    m_ShadowSampler = device->CreateSampler(SamplerDesc::ShadowComparePCF("SunGlare_ShadowPCF"));
}

} // namespace GameEngine::Engine::Renderer
