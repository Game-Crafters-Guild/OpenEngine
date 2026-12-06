#include "FarCapturePass.h"

#include "Assets/FarRepresentationCache.h"
#include "Engine/Rendering/CameraUtils.h"
#include "Engine/Rendering/DrawBindings.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialBinder.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/PipelineVariantCache.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/StickyGeometryBinder.h"
#include "Engine/Rendering/ViewLodPolicy.h"
#include "FarFormTable.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Common/MatrixUtils.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/ReverseZ.h"

#include <algorithm>
#include <cstring>
#include <span>

namespace GameEngine::Engine::Renderer
{

namespace
{

namespace RG = ::GameEngine::Rendering::RenderGraph;
using ::GameEngine::Rendering::MaterialKeyword;
using Mathematics::Matrix4x4;
using Mathematics::Vector3;

// The push-constant block of adapter_vertex.glsl's non-instanced path: a column-major mat4 and four vec4.
struct alignas(16) CapturePushConstants
{
    Matrix4x4 ModelMatrix;
    Mathematics::Vector4 NormalColumn0;
    Mathematics::Vector4 NormalColumn1;
    Mathematics::Vector4 NormalColumn2;
    Mathematics::Vector4 Extra; // x = the material's row index, as uint bits
};
static_assert(sizeof(Matrix4x4) == 64 && sizeof(Mathematics::Vector4) == 16, "the block packs 16 floats and 4 floats");
static_assert(sizeof(CapturePushConstants) == 128, "must match adapter_vertex.glsl's PC block");

CapturePushConstants MakePushConstants(const Matrix4x4& model, uint32 materialIndex)
{
    CapturePushConstants pushConstants{};
    pushConstants.ModelMatrix = model;
    const Matrix4x4 normal = Mathematics::Transpose(Mathematics::Inverse(model));
    pushConstants.NormalColumn0 = Mathematics::Vector4(normal[0][0], normal[0][1], normal[0][2], 0.0f);
    pushConstants.NormalColumn1 = Mathematics::Vector4(normal[1][0], normal[1][1], normal[1][2], 0.0f);
    pushConstants.NormalColumn2 = Mathematics::Vector4(normal[2][0], normal[2][1], normal[2][2], 0.0f);
    std::memcpy(&pushConstants.Extra.x, &materialIndex, sizeof(materialIndex));
    return pushConstants;
}

} // namespace

Rendering::PipelineFormatKey FarCaptureFormatKey()
{
    Rendering::PipelineFormatKey key{};
    key.ColorFormats[0] = kFarCaptureColorFormat;
    key.ColorFormats[1] = kFarCaptureNormalDepthFormat;
    key.ColorFormats[2] = kFarCaptureSurfaceFormat;
    key.ColorCount = 3;
    key.DepthFormat = kFarCaptureDepthFormat;
    key.RasterizationSamples = 1;
    return key;
}

FarCaptureTargets CreateFarCaptureTargets(RG::RGFrame& frame, const std::string& stem, uint32 width, uint32 height)
{
    const std::string colorName = stem + "Color";
    const std::string normalDepthName = stem + "NormalDepth";
    const std::string surfaceName = stem + "Extra";
    const std::string depthName = stem + "Depth";

    Rendering::TextureDesc desc{};
    desc.width = width;
    desc.height = height;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::RenderTarget) |
                 static_cast<uint32_t>(Rendering::TextureUsage::TransferSrc);
    FarCaptureTargets targets;
    desc.format = static_cast<uint32_t>(kFarCaptureColorFormat);
    desc.debugName = colorName.c_str();
    targets.Color = frame.CreateTexture(colorName.c_str(), desc);
    desc.format = static_cast<uint32_t>(kFarCaptureNormalDepthFormat);
    desc.debugName = normalDepthName.c_str();
    targets.NormalDepth = frame.CreateTexture(normalDepthName.c_str(), desc);
    desc.format = static_cast<uint32_t>(kFarCaptureSurfaceFormat);
    desc.debugName = surfaceName.c_str();
    targets.Surface = frame.CreateTexture(surfaceName.c_str(), desc);
    desc.format = static_cast<uint32_t>(kFarCaptureDepthFormat);
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::DepthStencil);
    desc.debugName = depthName.c_str();
    targets.Depth = frame.CreateTexture(depthName.c_str(), desc);
    return targets;
}

Rendering::ViewParamsUBO FarCaptureViewParams(const Rendering::CameraData& camera, float nearPlane, float farPlane,
                                              uint32 tileSide)
{
    Rendering::ViewParamsUBO params{};
    std::memcpy(params.ge_proj, camera.proj.Data(), sizeof(params.ge_proj));
    const ProjectionDepthTerms depthTerms = ProjectionDepthTerms::Of(camera.proj);
    params.ge_depthTerms[0] = depthTerms.M22;
    params.ge_depthTerms[1] = depthTerms.M32;
    params.ge_depthTerms[2] = depthTerms.M23;
    params.ge_depthTerms[3] = depthTerms.M33;
    params.ge_viewRanges[0] = nearPlane;
    params.ge_viewRanges[1] = farPlane;
    const Matrix4x4 invViewRel = Mathematics::Inverse(camera.viewRel);
    std::memcpy(params.ge_viewRel, camera.viewRel.Data(), sizeof(params.ge_viewRel));
    std::memcpy(params.ge_invViewRel, invViewRel.Data(), sizeof(params.ge_invViewRel));
    std::memcpy(params.ge_prevViewProjRel, camera.viewProjRel.Data(), sizeof(params.ge_prevViewProjRel));
    for (int axis = 0; axis < 3; ++axis)
        params.ge_cameraPosRel[axis] = invViewRel[3][axis];
    for (int axis = 0; axis < 4; ++axis)
        params.ge_renderOrigin[axis] = static_cast<float>(camera.renderOriginSector[axis]);
    params.ge_screenSize[0] = static_cast<float>(tileSide);
    params.ge_screenSize[1] = static_cast<float>(tileSide);
    params.ge_screenSize[2] = 1.0f / params.ge_screenSize[0];
    params.ge_screenSize[3] = 1.0f / params.ge_screenSize[1];
    return params;
}

bool BuildFarCaptureResources(RG::RGFrame& frame, RenderServices& services, const Rendering::CameraData& camera,
                              float nearPlane, float farPlane, uint32 tileSide, ResolvedPassResources& resources)
{
    const auto cameraUpload = frame.AllocUpload<Rendering::CameraData>();
    const auto viewUpload = frame.AllocUpload<Rendering::ViewParamsUBO>();
    const auto lightUpload = frame.AllocUpload<ForwardLightUBO>();
    const MaterialSystem::PackedSSBO materialParams = services.Materials().PackedMaterialParams();
    if (!cameraUpload.Valid() || !viewUpload.Valid() || !lightUpload.Valid() || !materialParams.Buffer.IsValid())
        return false;
    *cameraUpload.Ptr = camera;
    *viewUpload.Ptr = FarCaptureViewParams(camera, nearPlane, farPlane, tileSide);
    *lightUpload.Ptr = ForwardLightUBO{};
    resources.Buffers.PushBack({HashStringId("Cam"), cameraUpload.Buffer, cameraUpload.Offset, sizeof(Rendering::CameraData)});
    resources.Buffers.PushBack(
        {HashStringId("ViewParams"), viewUpload.Buffer, viewUpload.Offset, sizeof(Rendering::ViewParamsUBO)});
    resources.Buffers.PushBack({HashStringId("LightUBO"), lightUpload.Buffer, lightUpload.Offset, sizeof(ForwardLightUBO)});
    resources.Buffers.PushBack({HashStringId("Light"), lightUpload.Buffer, lightUpload.Offset, sizeof(ForwardLightUBO)});
    resources.Buffers.PushBack(
        {HashStringId("MaterialParams"), materialParams.Buffer, materialParams.Offset, materialParams.Size});
    return true;
}

void AddFarCapturePass(RG::RGFrame& frame, const std::string& name, const FarCaptureTargets& targets,
                       std::function<void(RG::RGContext&)> record)
{
    frame.AddPass(
        name.c_str(), Rendering::PassPhase::kEarlySetup,
        [targets](RG::RGPassBuilder& pass)
        {
            RG::RGAttachmentOps clear{};
            clear.Load = RG::RGLoadOp::Clear;
            clear.Store = RG::RGStoreOp::Store;
            pass.AttachColor(0, targets.Color, clear);
            pass.AttachColor(1, targets.NormalDepth, clear);
            pass.AttachColor(2, targets.Surface, clear);
            RG::RGAttachmentOps depthOps{};
            depthOps.Load = RG::RGLoadOp::Clear;
            depthOps.Store = RG::RGStoreOp::DontCare;
            depthOps.Clear.Depth = Rendering::ReverseZ::kClearFar;
            pass.AttachDepth(targets.Depth, depthOps, RG::RGDepthAccess::ReadWrite);
        },
        std::move(record));
}

Rendering::FrontFace FarCaptureWinding(const RenderServices& services, const Matrix4x4& transform)
{
    const Vector3 x(transform[0][0], transform[0][1], transform[0][2]);
    const Vector3 y(transform[1][0], transform[1][1], transform[1][2]);
    const Vector3 z(transform[2][0], transform[2][1], transform[2][2]);
    const Rendering::FrontFace base = services.GetFrontFace();
    return Vector3::Dot(x, Vector3::Cross(y, z)) >= 0.0f ? base : Rendering::FlipWinding(base);
}

FarCaptureRange FarCaptureLevelRange(const Rendering::MeshGPUEntry& entry, uint32 level)
{
    const uint32 clamped = std::min(level, entry.lodCount > 0u ? entry.lodCount - 1u : 0u);
    if (clamped == 0u)
        return {entry.firstIndex, entry.indexCount, static_cast<int32>(entry.vertexOffset)};
    return {entry.lodFirstIndex[clamped], entry.lodIndexCount[clamped],
            static_cast<int32>(entry.vertexOffset + entry.lodVertexOffset[clamped])};
}

uint32 FarSwitchLevel(const Rendering::MeshGPUEntry& entry, const FarFormLayout& layout,
                      const Mathematics::Matrix4x4& node, float switchSizePx, const FarLevelReference& levels)
{
    // The row that the far rows draw the part with (FarDrawGroups::GroupedRow): the far sphere in the part's frame.
    Rendering::MeshGPURowOverride sphere;
    sphere.BoundingCenter = entry.bounds.center;
    sphere.BoundingRadius = layout.SphereRadius / Rendering::MatrixUtils::LargestAxisScale(node.Data());
    const Rendering::GPUMesh row = Rendering::MeshGPURegistry::BuildRow(entry, levels.Mode, sphere);
    const ViewSseScales sse{levels.SseToCoverage, levels.SseToCoverageTight, levels.DensityBudget};
    const float radiusPx = ViewLodPolicy::FarBudgetEdgeRadiusPx(FarDensityTermPx(switchSizePx), levels.DensityBudget);
    return ViewLodPolicy::LevelAtRadius(row, radiusPx, Rendering::kLodSseFallbackViewportH, sse);
}

bool IsFarCaptureVariantReady(RenderServices& services, const Material& material, const Rendering::MeshGPUEntry& entry,
                              const Rendering::MeshGPUEntryBindings& bindings, Rendering::FrontFace winding)
{
    MaterialSystem& materials = services.Materials();
    const Rendering::VertexAttributeFlags flags =
        Rendering::BoundStreamVertexFlags(entry, bindings, material.IgnoresVertexColor());
    const PipelineVariantCache::VariantServeUnit* unit = materials.Variants().FindOrRequestCaptureVariant(
        material, flags, Rendering::PrimitiveTopology::TriangleList, winding);
    return unit && materials.Variants().EnsureConcreteWarm(material, unit->PipelineId, FarCaptureFormatKey());
}

bool RecordFarCaptureDraw(RenderServices& services, PassBindingContext& pass, StickyGeometryBinder& geometry,
                          RG::RGContext& ctx, const Material& material, const Rendering::MeshGPUEntry& entry,
                          const Rendering::MeshGPUEntryBindings& bindings, FarCaptureRange range,
                          const Matrix4x4& model, Rendering::FrontFace winding)
{
    MaterialSystem& materials = services.Materials();
    const Rendering::VertexAttributeFlags flags =
        Rendering::BoundStreamVertexFlags(entry, bindings, material.IgnoresVertexColor());
    const auto [pipeline, unit] = materials.Variants().GetOrCompileColorVariant(
        material, flags, Rendering::PrimitiveTopology::TriangleList, MaterialKeyword::SurfaceCapture, winding,
        ColorDepthTest::Material, ctx);
    // The gate checked the current version; a stale or cold serve would draw the wrong shader.
    if (!pipeline.IsValid() || !unit || unit->MaterialVersion != material.GetVersion())
        return false;
    const CapturePushConstants pushConstants = MakePushConstants(model, material.GetGpuSceneMaterialIndex());
    DrawBindings draw{};
    draw.PushConstants =
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(&pushConstants), sizeof(pushConstants));
    const Rendering::PipelineHandle bound = materials.Binder().BindMaterialForDraw(
        pass, material, flags, draw, pipeline, unit->VariantMeta.get(), 0,
        std::span<const Rendering::DescriptorSetLayoutId>(unit->SetLayouts));
    if (!bound.IsValid())
        return false;
    geometry.BindMesh(flags, bindings);
    ctx.Cmd->DrawIndexed(range.IndexCount, 1, range.FirstIndex, range.VertexOffset, 0);
    return true;
}

} // namespace GameEngine::Engine::Renderer
