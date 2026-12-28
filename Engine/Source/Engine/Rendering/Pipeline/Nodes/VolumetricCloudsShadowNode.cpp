#include "Engine/Rendering/Pipeline/Nodes/VolumetricCloudsShadowNode.h"

#include "Engine/Rendering/CloudShadowMap.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/VolumetricCloudsParamsUBO.h"

#include "Logger/Logger.h"
#include "Mathematics/Vector2.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <exception>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Engine::Renderer::Pipeline::Nodes
{
using namespace ::GameEngine::Rendering;

namespace
{
constexpr const char* kPackage = "Shaders/volumetric_clouds_shadow.shaderpkg";
constexpr uint32_t kWorkgroupSize = 8u;

// Mirror of the push constants of volumetric_clouds_shadow.comp.
struct CloudShadowPushConstants
{
    float ShaderAnimationTime = 0.0f;
    float Span = 0.0f;
    Mathematics::Vector2 CenterRel;
    Mathematics::Vector2 Shear;
    float PathPerHeight = 1.0f;
    int32_t Steps = 0;
};
static_assert(sizeof(CloudShadowPushConstants) == 32);

TextureDesc ShadowMapDesc(const char* name)
{
    TextureDesc desc{};
    desc.width = kCloudShadowMapSide;
    desc.height = kCloudShadowMapSide;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(TextureFormat::R16_FLOAT);
    desc.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource |
                                       TextureUsage::TransferDst);
    // The receivers sample it through the bindless array, whose descriptor claims one layout for its whole life.
    desc.sampledInGeneralLayout = true;
    desc.initialState = ResourceState::UnorderedAccess;
    desc.debugName = name;
    return desc;
}

// A new map lets all light through until a march is recorded: the receivers never read what nothing wrote.
void DeclareNewMapClear(ViewDeclare& d, RenderGraph::RGTexture map)
{
    d.Frame.AddPass(
        d.PassName("ClearNewMap").c_str(), PassPhase::kDefault,
        [&](RenderGraph::RGPassBuilder& p) { p.Write(map, RenderGraph::RGTextureWrite::CopyDst); },
        [map](RenderGraph::RGContext& ctx)
        {
            if (ctx.Cmd)
                ctx.Cmd->ClearColorImageSubresource(ctx.GetTexture(map), 0, 0, ColorLinear(1.0f, 1.0f, 1.0f, 1.0f));
        });
    d.Frame.MarkPersistentTextureInitialized(map);
}
} // namespace

bool VolumetricCloudsShadowNode::Initialize(std::string nodeId, std::string nodeJson, std::string* outError)
{
    m_Id = std::move(nodeId);
    const auto json = nlohmann::json::parse(nodeJson, nullptr, /*allow_exceptions*/ false);
    if (!json.is_object())
    {
        if (outError)
            *outError = "VolumetricCloudsShadow '" + m_Id + "': the node is not a JSON object";
        return false;
    }
    // A value of another type than a string throws: the pipeline's loader takes an error, not an exception.
    try
    {
        m_ShapeNoiseRef = json.value("shapeNoise", m_ShapeNoiseRef);
        m_DetailNoiseRef = json.value("detailNoise", m_DetailNoiseRef);
    }
    catch (const std::exception& e)
    {
        if (outError)
            *outError = "VolumetricCloudsShadow '" + m_Id + "': " + e.what();
        return false;
    }
    return true;
}

bool VolumetricCloudsShadowNode::EnsureKernel(IDevice& device)
{
    if (m_LoadAttempted)
        return m_PipelineId.IsValid();
    m_LoadAttempted = true;

    ShaderPackage pkg{};
    std::string loadError;
    const bool loaded = LoadShaderPkg(kPackage, device.PreferredShaderSource(), pkg, &loadError);
    const auto stage = pkg.stageBytes.find("cs");
    if (!loaded || stage == pkg.stageBytes.end() || stage->second.empty())
    {
        LOG_WARNING("VolumetricCloudsShadowNode: the clouds cast no shadow, {} did not load: {}", kPackage, loadError);
        return false;
    }

    constexpr std::array<const char*, kBindingCount> kBindingNames{"uShapeNoise", "uDetailNoise", "ViewParams",
                                                                   "CloudParams", "uTransmittance"};
    for (size_t i = 0; i < kBindingCount; ++i)
    {
        DescriptorType type{};
        if (!TryGetSet0BindingByName(pkg.meta, kBindingNames[i], m_Bindings[i], type))
        {
            LOG_WARNING("VolumetricCloudsShadowNode: the clouds cast no shadow, {} has no binding {}", kPackage,
                        kBindingNames[i]);
            return false;
        }
    }
    ComputePipelineDesc desc{};
    desc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(stage->second));
    desc.DebugName = "VolumetricClouds.Shadow";
    std::string error;
    MaterialHelper::ApplyShaderMetaToComputeDesc(
        device, pkg.meta, desc, MaterialBuilder::MergeMode::Auto, {true, 128},
        [this](uint32_t setIndex, DescriptorSetLayoutDesc& layout)
        {
            if (setIndex == 0)
                m_Set0Layout = layout;
        },
        &error);
    m_PipelineId = device.InternComputePipeline(std::move(desc));
    if (!m_PipelineId.IsValid())
        LOG_WARNING("VolumetricCloudsShadowNode: the clouds cast no shadow, no pipeline for {}: {}", kPackage, error);
    return m_PipelineId.IsValid();
}

void VolumetricCloudsShadowNode::DeclareForView(ViewDeclare& d)
{
    RenderServices& rs = d.Services;
    const PostProcessSettings& settings = rs.GetEffectivePostProcessSettings(d.View.id, d.View.worldId);
    if (!settings.IsVolumetricCloudsShadowActive() || !rs.Textures().IsBindlessEnabled())
        return;
    auto* shadows = rs.GetFeature<ShadowMapRenderFeature>();
    const CameraData* camera = rs.Views().FindCameraData(d.View.cameraId);
    const ExtractedLight* sun = SelectLitPrimaryDirectional(rs.GetWorldLights(d.View.worldId));
    if (!shadows || !camera || !sun || sun->castsShadows == 0 || !rs.GetDevice())
        return;

    const Mathematics::Vector3 towardSun{-sun->directionWS[0], -sun->directionWS[1], -sun->directionWS[2]};
    const auto projection = ComputeCloudShadowProjection(CameraEye(*camera), towardSun, settings.CloudsAltitude,
                                                         settings.CloudsShadowDistance);
    const RenderGraph::RGTexture shapeNoise = d.ResolveTexture(m_ShapeNoiseRef);
    const RenderGraph::RGTexture detailNoise = d.ResolveTexture(m_DetailNoiseRef);
    const PipelineBufferBindingRG viewParams = d.ResolveBuffer(Names::Res::ViewParams);
    if (!projection || !shapeNoise.IsValid() || !detailNoise.IsValid() || !viewParams.IsValid() ||
        !EnsureKernel(*rs.GetDevice()))
        return;

    const std::string& name = d.ViewName("VolumetricClouds.ShadowMap.View");
    bool newMap = false;
    const RenderGraph::RGTexture map =
        d.Frame.ImportPersistentTexture(name.c_str(), ShadowMapDesc(name.c_str()), &newMap);
    const auto params = d.Frame.AllocUpload<VolumetricCloudsParamsUBO>();
    if (!map.IsValid() || !params.Valid())
        return;
    if (newMap)
        DeclareNewMapClear(d, map);
    VolumetricCloudsParamsUBO ubo{};
    FillVolumetricCloudsParamsUBO(settings, ubo);
    FillVolumetricCloudsNoiseOrigin(CameraRenderOriginSector(*camera), ubo);
    *params.Ptr = ubo;

    const Mathematics::Vector3 centerRel = ViewRelativePoint(*camera, projection->Center);
    CloudShadowPushConstants constants;
    constants.ShaderAnimationTime = rs.GetShaderAnimationTimeSeconds();
    constants.Span = projection->Span;
    constants.CenterRel = {centerRel.x, centerRel.z};
    constants.Shear = {projection->ShearX, projection->ShearZ};
    constants.PathPerHeight = projection->PathPerHeight;
    constants.Steps = CloudShadowSteps(settings.CloudsThickness, projection->PathPerHeight);

    const SamplerHandle noiseSampler = rs.Textures().GetSampler(SamplerPreset::BilinearRepeat);
    d.Frame.AddPass(
        d.PassName().c_str(), PassPhase::kDefault,
        [&](RenderGraph::RGPassBuilder& p)
        {
            p.Read(shapeNoise, RenderGraph::RGTextureRead::SampledCompute);
            p.Read(detailNoise, RenderGraph::RGTextureRead::SampledCompute);
            p.Write(map, RenderGraph::RGTextureWrite::Storage);
        },
        [this, shapeNoise, detailNoise, map, constants, viewParams, noiseSampler,
         paramsBuffer = params.Buffer, paramsOffset = params.Offset](RenderGraph::RGContext& ctx)
        {
            IDevice* device = ctx.GetDevice();
            const PipelineHandle pipeline = ctx.GetOrCreatePipelineVariant(m_PipelineId);
            if (!device || !ctx.Cmd || !pipeline.IsValid())
                return;
            const DescriptorWrite writes[] = {
                {.Binding = m_Bindings[0],
                 .Type = DescriptorType::CombinedImageSampler,
                 .Texture = ctx.GetTexture(shapeNoise),
                 .Sampler = noiseSampler},
                {.Binding = m_Bindings[1],
                 .Type = DescriptorType::CombinedImageSampler,
                 .Texture = ctx.GetTexture(detailNoise),
                 .Sampler = noiseSampler},
                {.Binding = m_Bindings[2],
                 .Type = DescriptorType::UniformBuffer,
                 .Buffer = viewParams.Buffer,
                 .Offset = viewParams.Offset,
                 .Range = viewParams.Size},
                {.Binding = m_Bindings[3],
                 .Type = DescriptorType::UniformBuffer,
                 .Buffer = paramsBuffer,
                 .Offset = paramsOffset,
                 .Range = sizeof(VolumetricCloudsParamsUBO)},
                {.Binding = m_Bindings[4], .Type = DescriptorType::StorageImage, .Texture = ctx.GetTexture(map)}};
            static_assert(std::size(writes) == kBindingCount);
            const DescriptorSetHandle set =
                device->GetOrCreateDescriptorSet(m_Set0Layout, writes, "VolumetricClouds.Shadow.Set0");
            if (!set.IsValid())
                return;
            ctx.Cmd->SetPipeline(pipeline);
            ctx.Cmd->BindDescriptorSet(0, set, pipeline);
            ctx.Cmd->SetPushConstants(constants);
            constexpr uint32_t kGroups = (kCloudShadowMapSide + kWorkgroupSize - 1) / kWorkgroupSize;
            ctx.Cmd->Dispatch(kGroups, kGroups, 1);
        });

    // The shading passes read the map through the bindless array: the world pass declares the read.
    rs.EmitForwardSampledRead(d.Frame, d.View.id, map);
    CloudShadowMap published;
    published.Projection = *projection;
    published.Map = map;
    published.Texture = d.Frame.PhysicalTexture(map);
    published.LayerThickness = settings.CloudsThickness;
    published.Strength = settings.CloudsShadowStrength * CloudShadowSunStrength(towardSun);
    shadows->PublishCloudShadowMap(d.View.id, d.Frame.FrameIndex(), published, rs);
}

} // namespace GameEngine::Engine::Renderer::Pipeline::Nodes
