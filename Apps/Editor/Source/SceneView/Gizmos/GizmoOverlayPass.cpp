#include "SceneView/Gizmos/GizmoOverlayPass.h"

#include "Core/CpuProfiler.h"
#include "Logger/Logger.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Pipeline/PipelineDescTranslator.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "SceneView/SceneViewOverlayShared.h"

#include <array>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine::Editor::SceneTools
{

using namespace Rendering;
using Mathematics::Matrix4x4;
using Mathematics::Vector4;

namespace
{

// The GPU boundary: lines.vert's push constants.
struct GizmoPointPush
{
    Matrix4x4 Model;
    Color DrawColor;
};
static_assert(sizeof(GizmoPointPush) == 80, "GizmoPointPush must match the push constants of lines.vert");

// The GPU boundary: the push constants of the instanced gizmo stages. gizmo_thick_line.vert reads the eye from
// Parameters, gizmo_marker.vert the shape from its x, and gizmo_line_shape.vert the color only.
struct GizmoInstancePush
{
    Color DrawColor;
    Vector4 Parameters;
};
static_assert(sizeof(GizmoInstancePush) == 32, "GizmoInstancePush must match the instanced gizmo stages");

constexpr std::uint32_t kPointStride = sizeof(Vector4);
constexpr std::uint32_t kPointBinding = 0;
// The shapes' instances bind beside their points; the other instances take the first slot.
constexpr std::uint32_t kShapeInstanceBinding = 1;

struct ShaderStages
{
    std::vector<uint8_t> Vertex;
    std::vector<uint8_t> Fragment;

    bool IsLoaded() const { return !Vertex.empty() && !Fragment.empty(); }
};

struct GizmoShaders
{
    ShaderStages Points;
    ShaderStages ThickLines;
    ShaderStages Markers;
    ShaderStages LineShapes;

    bool AreLoaded() const
    {
        return Points.IsLoaded() && ThickLines.IsLoaded() && Markers.IsLoaded() && LineShapes.IsLoaded();
    }
};

ShaderStages LoadInstanceStages(const char* path, ShaderSourceKind kind)
{
    ShaderStages stages;
    std::string error;
    if (!LoadShaderPackageStages(path, kind, stages.Vertex, stages.Fragment, error))
        Logger::Log::Error("Scene View gizmos: {} did not load ({}), so no gizmo draws. Rebuild the Editor target to "
                           "stage it.",
                           path, error);
    return stages;
}

GizmoShaders LoadGizmoShaders(ShaderSourceKind kind)
{
    GizmoShaders shaders;
    LoadEditorLinesShaderBytes(kind, shaders.Points.Vertex, shaders.Points.Fragment);
    shaders.ThickLines = LoadInstanceStages("Shaders/gizmo_thick_line.shaderpkg", kind);
    shaders.Markers = LoadInstanceStages("Shaders/gizmo_marker.shaderpkg", kind);
    shaders.LineShapes = LoadInstanceStages("Shaders/gizmo_line_shape.shaderpkg", kind);
    return shaders;
}

DescriptorSetLayoutDesc CameraSetLayout()
{
    DescriptorSetLayoutDesc layout{};
    layout.debugName = "SV_Gizmos_Set0";
    DescriptorBinding camera{};
    camera.binding = 5;
    camera.type = DescriptorType::UniformBuffer;
    camera.count = 1;
    camera.shaderStages = kShaderStageVertex;
    layout.bindings.push_back(camera);
    return layout;
}

const DescriptorSetDesc& CameraSet()
{
    static const DescriptorSetDesc set{
        .layout = CameraSetLayout(), .debugName = "SV_Gizmos_DS", .transient = true};
    return set;
}

// The pipeline state that every gizmo geometry shares; the caller adds the vertex input and the depth compare.
PipelineDesc BaseGizmoPipeline(const ShaderStages& stages, PrimitiveTopology topology, std::uint32_t pushSize)
{
    PipelineDesc pd{};
    pd.type = PipelineType::Graphics;
    pd.vertexShader = stages.Vertex;
    pd.pixelShader = stages.Fragment;
    pd.topology = topology;
    pd.AddDynamicState(DynamicState::Viewport);
    pd.AddDynamicState(DynamicState::Scissor);
    pd.colorAttachmentFormats.push_back(0u); // auto from the pass's format key
    pd.depthAttachmentFormat = 0;
    pd.rasterizationSamples = 0;
    // Triangle gizmos include camera-facing quads with runtime-generated winding, so nothing culls.
    pd.SetCullingMode(CullModeFlagBits::None);
    // Alpha-over into a target that the composite reads as premultiplied: color by SrcAlpha, coverage by One.
    // EnableBlending copies the color factors onto alpha, and SrcAlpha on coverage would store its square.
    pd.EnableBlending(true);
    pd.colorBlendState.attachments[0].srcAlphaBlendFactor = BlendFactor::One;
    pd.descriptorSetLayouts.push_back(CameraSet().layout);
    PipelineDesc::PushConstantRangeDesc push{};
    push.offset = 0;
    push.size = pushSize;
    push.stagesMask = kShaderStageVertex;
    pd.pushConstantRanges = {push};
    return pd;
}

void AddPointInput(PipelineDesc& pd)
{
    pd.vertexBindings.push_back({kPointBinding, kPointStride, /*inputRate=*/0u});
    pd.vertexAttributes.push_back({0u, kPointBinding, Format::R32G32B32_FLOAT, 0u});
}

// Adds `vectorCount` attributes of four floats from `firstLocation`, read once for each instance.
void AddInstanceInput(PipelineDesc& pd, std::uint32_t binding, std::uint32_t firstLocation, std::uint32_t vectorCount)
{
    constexpr std::uint32_t kVectorSize = sizeof(Vector4);
    pd.vertexBindings.push_back({binding, vectorCount * kVectorSize, /*inputRate=*/1u});
    for (std::uint32_t i = 0; i < vectorCount; ++i)
        pd.vertexAttributes.push_back(
            {firstLocation + i, binding, Format::R32G32B32A32_FLOAT, i * kVectorSize});
}

GraphicsPipelineId InternDepthVariant(IDevice& device, PipelineDesc desc, CompareOp compare, const char* name)
{
    desc.debugName = name;
    desc.EnableDepthTest(true, compare);
    // EnableDepthTest also turns depth writes on, and the overlay binds the scene's depth read-only.
    desc.depthStencilState.depthWriteEnable = false;
    return PipelineDescTranslator::InternGraphics(device, desc);
}

// The three depth tests of one geometry: in front of the scene's depth, behind it, and none for the draws on top.
// `names` holds their debug names in that order.
GizmoPipelineIdCache::DepthVariants InternDepthVariants(IDevice& device, const PipelineDesc& desc,
                                                        const std::array<const char*, 3>& names)
{
    return {.Visible = InternDepthVariant(device, desc, ReverseZ::kNearerOrEqual, names[0]),
            .Occluded = InternDepthVariant(device, desc, ReverseZ::kFarther, names[1]),
            .Always = InternDepthVariant(device, desc, CompareOp::Always, names[2])};
}

const GizmoPipelineIdCache::DepthVariants& PipelinesFor(const GizmoPipelineIdCache::Ids& ids, GizmoDrawKind kind,
                                                        bool triangles)
{
    switch (kind)
    {
        case GizmoDrawKind::ThickLines:
            return ids.ThickLines;
        case GizmoDrawKind::Markers:
            return ids.Markers;
        case GizmoDrawKind::LineShape:
            return ids.LineShapes;
        case GizmoDrawKind::Vertices:
            break;
    }
    return triangles ? ids.Triangles : ids.Lines;
}

// Which of a kind's depth variants a part of the pass draws with.
using DepthVariant = GraphicsPipelineId GizmoPipelineIdCache::DepthVariants::*;

// Records gizmo draws into one pass and binds a pipeline only when the next draw needs another.
class GizmoDrawRecorder
{
public:
    GizmoDrawRecorder(RenderGraph::RGContext& context, const GizmoPipelineIdCache::Ids& ids,
                      const GizmoOverlayGeometry& geometry, DescriptorSetHandle cameraSet)
        : m_Context(context)
        , m_Ids(ids)
        , m_Geometry(geometry)
        , m_CameraSet(cameraSet)
    {
    }

    // Draws the draws of `depthMode` with the pipelines' `variant`, their alpha scaled by `alphaScale`.
    void Record(GizmoDepthMode depthMode, DepthVariant variant, float alphaScale)
    {
        for (const GizmoOverlayDraw& draw : m_Geometry.LineDraws)
            if (draw.DepthMode == depthMode)
                RecordDraw(draw, PipelinesFor(m_Ids, draw.Kind, /*triangles=*/false).*variant, alphaScale);
        for (const GizmoOverlayDraw& draw : m_Geometry.TriangleDraws)
            if (draw.DepthMode == depthMode)
                RecordDraw(draw, PipelinesFor(m_Ids, draw.Kind, /*triangles=*/true).*variant, alphaScale);
    }

private:
    void RecordDraw(const GizmoOverlayDraw& draw, GraphicsPipelineId pipeline, float alphaScale)
    {
        if (!Bind(pipeline))
            return;
        CommandList& commands = *m_Context.Cmd;
        const Color color(draw.DrawColor.r, draw.DrawColor.g, draw.DrawColor.b, draw.DrawColor.a * alphaScale);
        if (draw.Kind == GizmoDrawKind::Vertices)
        {
            commands.SetPushConstants(GizmoPointPush{Matrix4x4::Identity(), color});
        }
        else
        {
            const Vector4 parameters = draw.Kind == GizmoDrawKind::Markers
                                           ? Vector4(static_cast<float>(draw.MarkerShape), 0.0f, 0.0f, 0.0f)
                                           : m_Geometry.Eye;
            commands.SetPushConstants(GizmoInstancePush{color, parameters});
        }
        commands.Draw(draw.VertexCount, draw.InstanceCount, draw.FirstVertex, draw.FirstInstance);
    }

    bool Bind(GraphicsPipelineId pipeline)
    {
        if (pipeline == m_Bound)
            return m_BoundIsReady;
        m_Bound = pipeline;
        const PipelineHandle handle = m_Context.GetOrCreatePipelineVariant(pipeline);
        m_BoundIsReady = handle.IsValid();
        if (!m_BoundIsReady)
            return false;
        CommandList& commands = *m_Context.Cmd;
        commands.SetPipeline(handle);
        commands.BindDescriptorSet(0, m_CameraSet, handle);
        commands.SetVertexBuffer(m_Geometry.Vertices, kPointBinding);
        commands.SetVertexBuffer(m_Geometry.Vertices, kShapeInstanceBinding);
        return true;
    }

    RenderGraph::RGContext& m_Context;
    const GizmoPipelineIdCache::Ids& m_Ids;
    const GizmoOverlayGeometry& m_Geometry;
    DescriptorSetHandle m_CameraSet;
    GraphicsPipelineId m_Bound{};
    bool m_BoundIsReady = false;
};

} // namespace

GizmoOverlayGeometry UploadGizmoGeometry(RenderGraph::RGFrame& frame, const GizmoRenderContext& context,
                                         const Matrix4x4& viewRel)
{
    GE_CPU_PROFILE_SCOPE("Gizmo.Upload");
    GizmoOverlayGeometry geometry;
    const GizmoOverlayStreams streams(context.GetViewId());
    if (streams.GetByteSize() == 0u)
        return geometry;
    const RenderGraph::RGUploadRing::Alloc block =
        frame.AllocUpload(streams.GetByteSize(), GizmoOverlayStreams::kAlignment);
    if (!block.Valid())
        return geometry;
    // The draws outlive this call: the pass records them when the graph executes.
    const auto lineDraws = frame.AllocateArrayForOverwrite<GizmoOverlayDraw>(streams.GetLineDrawCount());
    const auto triangleDraws = frame.AllocateArrayForOverwrite<GizmoOverlayDraw>(streams.GetTriangleDrawCount());
    streams.Write(static_cast<std::byte*>(block.Ptr), block.Offset, viewRel, lineDraws, triangleDraws);
    geometry.Vertices = block.Buffer;
    geometry.LineDraws = lineDraws;
    geometry.TriangleDraws = triangleDraws;
    if (const Mathematics::WorldPosition* eye = context.GetCameraWorldPosition())
        geometry.Eye = Vector4(context.ToDrawFrame(*eye).FromRenderOrigin(), 0.0f);
    if (context.HasOrthoHeight())
        geometry.Eye.w = context.GetOrthoHeight() * kOrthoEffectiveDistanceFactor;
    return geometry;
}

bool EnsureGizmoGeometryPipelines(IDevice& device, GizmoPipelineIdCache::Ids& ids)
{
    if (ids.HasGeometry())
        return true;
    // Loaded once for the process: a package that is missing is reported once and not read again each frame.
    static const GizmoShaders shaders = LoadGizmoShaders(device.PreferredShaderSource());
    if (!shaders.AreLoaded())
        return false;

    PipelineDesc lines = BaseGizmoPipeline(shaders.Points, PrimitiveTopology::LineList, sizeof(GizmoPointPush));
    AddPointInput(lines);
    ids.Lines = InternDepthVariants(device, lines,
                                    {"SV_Gizmos_Lines", "SV_Gizmos_Lines_Occluded", "SV_Gizmos_Lines_Always"});

    PipelineDesc triangles =
        BaseGizmoPipeline(shaders.Points, PrimitiveTopology::TriangleList, sizeof(GizmoPointPush));
    AddPointInput(triangles);
    ids.Triangles = InternDepthVariants(
        device, triangles, {"SV_Gizmos_Triangles", "SV_Gizmos_Triangles_Occluded", "SV_Gizmos_Triangles_Always"});

    PipelineDesc thickLines =
        BaseGizmoPipeline(shaders.ThickLines, PrimitiveTopology::TriangleList, sizeof(GizmoInstancePush));
    AddInstanceInput(thickLines, kPointBinding, 0u, sizeof(GizmoThickLine) / sizeof(Vector4));
    ids.ThickLines = InternDepthVariants(
        device, thickLines, {"SV_Gizmos_ThickLines", "SV_Gizmos_ThickLines_Occluded", "SV_Gizmos_ThickLines_Always"});

    PipelineDesc markers =
        BaseGizmoPipeline(shaders.Markers, PrimitiveTopology::TriangleList, sizeof(GizmoInstancePush));
    AddInstanceInput(markers, kPointBinding, 0u, sizeof(GizmoMarker) / sizeof(Vector4));
    ids.Markers = InternDepthVariants(
        device, markers, {"SV_Gizmos_Markers", "SV_Gizmos_Markers_Occluded", "SV_Gizmos_Markers_Always"});

    PipelineDesc shapes =
        BaseGizmoPipeline(shaders.LineShapes, PrimitiveTopology::LineList, sizeof(GizmoInstancePush));
    AddPointInput(shapes);
    AddInstanceInput(shapes, kShapeInstanceBinding, 1u, sizeof(GizmoShapeInstance) / sizeof(Vector4));
    ids.LineShapes = InternDepthVariants(
        device, shapes, {"SV_Gizmos_LineShapes", "SV_Gizmos_LineShapes_Occluded", "SV_Gizmos_LineShapes_Always"});
    return ids.HasGeometry();
}

void RecordGizmoGeometry(RenderGraph::RGContext& context, const GizmoPipelineIdCache::Ids& ids,
                         const GizmoCameraBlock& camera, const GizmoOverlayGeometry& geometry)
{
    IDevice* device = context.GetDevice();
    if (!context.Cmd || !device || !camera.IsValid() || geometry.IsEmpty())
        return;
    const DescriptorSetHandle cameraSet = device->CreateDescriptorSet(CameraSet());
    if (!cameraSet.IsValid())
        return;
    device->UpdateBufferBinding(cameraSet, 5, camera.Buffer, static_cast<std::uint32_t>(camera.Offset),
                                static_cast<std::uint32_t>(sizeof(CameraData)));

    using Variants = GizmoPipelineIdCache::DepthVariants;
    GizmoDrawRecorder recorder(context, ids, geometry, cameraSet);
    // The pass blends in the order of its draws. The backdrops on top of the scene go first and the handles last. The
    // occluded draw goes before the visible one: where two primitives share a pixel, the one at full strength wins.
    for (const GizmoDepthMode mode : kGizmoDepthModeDrawOrder)
    {
        if (mode != GizmoDepthMode::SceneDepth)
        {
            recorder.Record(mode, &Variants::Always, 1.0f);
            continue;
        }
        recorder.Record(mode, &Variants::Occluded, kGizmoOccludedAlphaScale);
        recorder.Record(mode, &Variants::Visible, 1.0f);
    }
}

} // namespace GameEngine::Editor::SceneTools
