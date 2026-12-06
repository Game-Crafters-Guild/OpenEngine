#pragma once

// The surface capture pass of a far form (designs/rendering/far-representation.md, 3b): direct draws of
// registered materials in the GE_SURFACE_CAPTURE shape into three targets, through the non-instanced fetch
// form of the vertex adapter. The bake records its strips with these pieces, and so does a capture of the
// far card through its far material.

#include "Engine/Rendering/PassBindingContext.h"
#include "Mathematics/Matrix4x4.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/ViewParamsLayout.h"
#include "Types/Types.h"

#include <functional>
#include <string>

namespace GameEngine
{
struct FarFormLayout;
struct FarLevelReference;
} // namespace GameEngine

namespace GameEngine::Rendering
{
struct MeshGPUEntry;
struct MeshGPUEntryBindings;
class MeshGPURegistry;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{

class Material;
class RenderServices;
class StickyGeometryBinder;

inline constexpr Rendering::TextureFormat kFarCaptureColorFormat = Rendering::TextureFormat::RGBA8_SRGB;
inline constexpr Rendering::TextureFormat kFarCaptureNormalDepthFormat = Rendering::TextureFormat::R16G16B16A16_FLOAT;
inline constexpr Rendering::TextureFormat kFarCaptureSurfaceFormat = Rendering::TextureFormat::RGBA8_UNORM;
inline constexpr Rendering::TextureFormat kFarCaptureDepthFormat = Rendering::TextureFormat::D32_FLOAT;

/// The formats of a capture pass: the three color targets and the depth target, one sample.
Rendering::PipelineFormatKey FarCaptureFormatKey();

/// The targets of one capture pass.
struct FarCaptureTargets
{
    Rendering::RenderGraph::RGTexture Color;
    Rendering::RenderGraph::RGTexture NormalDepth;
    Rendering::RenderGraph::RGTexture Surface;
    Rendering::RenderGraph::RGTexture Depth;

    bool IsValid() const { return Color.IsValid() && NormalDepth.IsValid() && Surface.IsValid() && Depth.IsValid(); }
};

/// Creates the transient targets of a `width` x `height` capture pass, named `<stem>Color`, `<stem>NormalDepth`,
/// `<stem>Extra` and `<stem>Depth`; the color targets can be read back.
FarCaptureTargets CreateFarCaptureTargets(Rendering::RenderGraph::RGFrame& frame, const std::string& stem,
                                          uint32 width, uint32 height);

/// The view parameters of a capture camera whose depth range is [nearPlane, farPlane] and whose viewport is
/// `tileSide` pixels square.
Rendering::ViewParamsUBO FarCaptureViewParams(const Rendering::CameraData& camera, float nearPlane, float farPlane,
                                              uint32 tileSide);

/// The buffers of a capture pass: `camera`, its view parameters, a light block of zeros (the capture lights
/// nothing) and the packed material parameters. False when an upload or the material buffer is missing.
bool BuildFarCaptureResources(Rendering::RenderGraph::RGFrame& frame, RenderServices& services,
                              const Rendering::CameraData& camera, float nearPlane, float farPlane, uint32 tileSide,
                              ResolvedPassResources& resources);

/// Declares the capture pass `name` that clears `targets` and records `record`. The pass runs in the early
/// setup phase, before every view.
void AddFarCapturePass(Rendering::RenderGraph::RGFrame& frame, const std::string& name, const FarCaptureTargets& targets,
                       std::function<void(Rendering::RenderGraph::RGContext&)> record);

/// The winding a part draws with: the renderer's base winding, flipped for a mirroring transform as the world
/// pass flips a mirrored instance. With the world pass's viewport form, camera handedness and cull, a
/// one-sided surface then shows the side the world shows from that eye.
Rendering::FrontFace FarCaptureWinding(const RenderServices& services, const Mathematics::Matrix4x4& transform);

/// One index range of a registered submesh.
struct FarCaptureRange
{
    uint32 FirstIndex = 0;
    uint32 IndexCount = 0;
    int32 VertexOffset = 0;
};

/// The range of level `level` of `entry`, clamped to its last level: LOD0 for level 0.
FarCaptureRange FarCaptureLevelRange(const Rendering::MeshGPUEntry& entry, uint32 level);

/// The level of `entry` that its mesh draws at the far form's budget edge, at a bias of 0, in a view of the
/// project's level inputs `levels`: the scatter's scan on the far rows' row of a part placed by `node`. The bake
/// draws this level of each part, and the match check compares the quad with it.
uint32 FarSwitchLevel(const Rendering::MeshGPUEntry& entry, const FarFormLayout& layout,
                      const Mathematics::Matrix4x4& node, float switchSizePx, const FarLevelReference& levels);

/// Whether the capture variant of `material` for `entry` is resident at the pass's formats: requests it, and
/// its backend pipeline, when it is not. A draw from a cold variant would be skipped.
bool IsFarCaptureVariantReady(RenderServices& services, const Material& material, const Rendering::MeshGPUEntry& entry,
                              const Rendering::MeshGPUEntryBindings& bindings, Rendering::FrontFace winding);

/// Records one draw of `range` of `entry` with `material` and the model matrix `model`, binding its geometry through
/// the pass's `geometry`. False, with nothing drawn, when the capture variant is cold or older than the material, or
/// the material does not bind.
bool RecordFarCaptureDraw(RenderServices& services, PassBindingContext& pass, StickyGeometryBinder& geometry,
                          Rendering::RenderGraph::RGContext& ctx, const Material& material,
                          const Rendering::MeshGPUEntry& entry, const Rendering::MeshGPUEntryBindings& bindings,
                          FarCaptureRange range, const Mathematics::Matrix4x4& model, Rendering::FrontFace winding);

} // namespace GameEngine::Engine::Renderer
