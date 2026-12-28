#pragma once

#include "Mathematics/Vector4.h"
#include "Rendering/Core/Device.h"
#include "SceneView/Gizmos/GizmoOverlayStreams.h"
#include "SceneView/Gizmos/GizmoPipelineIdCache.h"

#include <cstdint>
#include <span>

namespace GameEngine::Rendering::RenderGraph
{
class RGContext;
class RGFrame;
} // namespace GameEngine::Rendering::RenderGraph

namespace GameEngine::Editor::SceneTools
{

/// The gizmos of one view and frame as the overlay pass draws them. The spans live in the graph's frame arena, so an
/// execute closure captures it by value.
struct GizmoOverlayGeometry
{
    Rendering::BufferHandle Vertices{};
    std::span<const GizmoOverlayDraw> LineDraws;
    std::span<const GizmoOverlayDraw> TriangleDraws;
    // xyz = the eye relative to the render origin, w = the distance an orthographic view gives every thick line, or 0.
    Mathematics::Vector4 Eye;

    bool IsEmpty() const { return LineDraws.empty() && TriangleDraws.empty(); }
};

/// The camera block that every gizmo pipeline reads at set 0, binding 5.
struct GizmoCameraBlock
{
    Rendering::BufferHandle Buffer{};
    std::uint64_t Offset = 0;

    bool IsValid() const { return Buffer.IsValid(); }
};

/// Uploads what the gizmos recorded for the view of `context` in this frame. Empty when they recorded nothing.
GizmoOverlayGeometry UploadGizmoGeometry(Rendering::RenderGraph::RGFrame& frame, const GizmoRenderContext& context,
                                         const Mathematics::Matrix4x4& viewRel);

/// Interns the geometry pipelines that `ids` lacks. False when a shader package does not load.
bool EnsureGizmoGeometryPipelines(Rendering::IDevice& device, GizmoPipelineIdCache::Ids& ids);

/// Records the draws of `geometry` in the order of `kGizmoDepthModeDrawOrder`. A pipeline that is not ready skips its
/// draws.
void RecordGizmoGeometry(Rendering::RenderGraph::RGContext& context, const GizmoPipelineIdCache::Ids& ids,
                         const GizmoCameraBlock& camera, const GizmoOverlayGeometry& geometry);

} // namespace GameEngine::Editor::SceneTools
