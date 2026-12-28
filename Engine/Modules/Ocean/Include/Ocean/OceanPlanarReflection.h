#pragma once

#include "Engine/Rendering/ViewRegistry.h" // ViewRegistry::DerivedCullView
#include "Ocean/OceanFrameStamp.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"

#include "Types/FlatMap.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine::Rendering
{
class IDevice;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{
class RenderServices;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Engine::Renderer::Pipeline
{
struct ViewDeclare;
} // namespace GameEngine::Engine::Renderer::Pipeline

namespace GameEngine::Ocean
{

class OceanClipSim;
struct OceanAnchor;
struct OceanParamsGPU;

/// The pass keywords of the planar mirror's world pass: the IBL and sky light of the view it reflects
/// (`declaringWorldPass`) and that view's height fog (`fog`). The mirror runs no cluster cull, cascade pass or
/// depth prepass, so it draws without ForwardPlus, Shadows and the other per-view keywords.
constexpr Rendering::MaterialKeyword PlanarReflectionWorldPassKeywords(Rendering::MaterialKeyword declaringWorldPass,
                                                                       Rendering::MaterialKeyword fog)
{
    using Rendering::MaterialKeyword;
    constexpr MaterialKeyword kDeclaringViewLight =
        MaterialKeyword::IBL | MaterialKeyword::SkyLightSphere | MaterialKeyword::SkyLightFlatHeight;
    return MaterialKeyword::Instanced | (declaringWorldPass & kDeclaringViewLight) | (fog & MaterialKeyword::HeightFog);
}

// Renders the world a second time, reflected across the sea plane, into a scaled color texture the ocean
// surface samples for mirror-like reflections (the reference's planar OceanPlanarReflection + _ReflectionTex).
// Its world pass draws the blended meshes too, in the batched order.
//
// One mirror per view that draws water, keyed by that view's id, because each
// view's reflection is its own camera mirrored: the editor's Scene View and Game
// View (and every recording) each see their own. Two views that both see water
// cost two reflection world passes.
//
// Unlike the other ocean sims (compute passes), this re-renders scene GEOMETRY,
// so it reuses the engine's multi-view machinery instead of a bespoke shader:
//   - Per mirror, a persistent secondary view + camera. The view is marked
//     activeRenderPipeline=false (the main pipeline skips it) but keeps the main
//     view's render-layer mask + world id, so render extraction STILL submits the
//     whole scene to it (extraction gates on the view's render layers, not on the
//     pipeline-active flag). We then drive its world pass explicitly, mirroring
//     the editor thumbnail path.
//   - Each frame: mirror the view's camera across y = SeaLevel (a Householder
//     reflection), build the secondary view's draw stream (lights, batch keys,
//     bucketer), and AddWorldPassForView into a target sized to that view.
//   - The mirror matrix flips triangle winding; the view is flagged
//     SetViewWorldPassFlipY so the world pass inverts the viewport Y to keep the
//     baked front face correct. The image lands vertically mirrored, which the
//     surface compensates for by flipping V when sampling.
//
// The colour targets are owned here (stable physicals) so the forward
// contributor can bind a view's target descriptor-direct on that view's surface
// draw, exactly like the SceneColorGrab refraction grab; a settle pass returns it
// to ShaderResource each frame. A view's mirror is made at its first declare and
// released with its hidden view, camera and target when the view is released
// (ViewRegistry::RegisterViewReleased). A view that stops seeing water keeps its
// mirror until the view is released. Degrades cleanly: any decline (no
// camera, the bucketer can't schedule this frame) leaves the surface on the
// procedural sky dome (the PlanarReflectionAvailable gate stays 0).
class OceanPlanarReflection
{
public:
    // One view's mirror: the hidden reflection view and camera, and the target
    // its world pass renders into.
    struct Mirror
    {
        ::GameEngine::Rendering::CameraId CameraId = 0;
        ::GameEngine::Rendering::ViewId ViewId = 0;
        ::GameEngine::Rendering::TextureHandle ColorTexture; // scaled RGBA16F
        uint32_t Width = 0;
        uint32_t Height = 0;
        // The render-graph frame the reflection was produced in; kNever when it declined.
        OceanFrameStamp Ready;
        // "Ocean_PlanarReflection_View<id>": the reflection view, its camera, its
        // colour target and its render-graph import. The view registry holds it by
        // pointer.
        std::string Name;
        std::string DepthName;

        // True when the reflection was produced in render-graph frame `frame` (RGFrame::FrameIndex).
        bool IsReady(uint64 frame) const
        {
            return ColorTexture.IsValid() && Ready.IsFrame(frame);
        }
    };

    ~OceanPlanarReflection();

    // Records the reflection capture of d.View for this frame. Returns true when
    // the view's reflection texture is available to bind on its ocean surface
    // this frame. The camera mirrors across params.SeaLevel.
    bool DeclareForView(Engine::Renderer::Pipeline::ViewDeclare& d, const OceanParamsGPU& params,
                        const OceanClipSim& clip, const OceanAnchor& anchor, float resolutionScale);

    // The mirror of a main view; null when the view has none.
    const Mirror* Find(::GameEngine::Rendering::ViewId viewId) const;

    /// Appends the mirror of `source` with the camera DeclareForView gives it (`sourceCamera` mirrored across
    /// y = `seaLevel`). Nothing before the first DeclareForView allocates the mirror view, or for a camera
    /// with no projection. The caller applies the ocean's per-view gate.
    void AppendMirrorCullView(::GameEngine::Rendering::ViewId source,
                              const ::GameEngine::Rendering::CameraData& sourceCamera, float seaLevel,
                              std::vector<Engine::Renderer::ViewRegistry::DerivedCullView>& out) const;

    /// Registers `provider` once as the source of the mirrors' cull views
    /// (ViewRegistry::RegisterDerivedCullViews); a later call keeps the first registration. The
    /// registration ends with this object.
    void EnsureCullViewProvider(Engine::Renderer::ViewRegistry& views,
                                Engine::Renderer::ViewRegistry::DerivedCullViewProvider provider);

    // True for a hidden reflection view this object owns. The ocean's own
    // contributor skips the surface there (water must not reflect itself).
    bool IsReflectionView(::GameEngine::Rendering::ViewId viewId) const;

    ::GameEngine::Rendering::SamplerHandle GetSampler() const { return m_Sampler; }

    // Re-import a view's reflection colour into this frame's graph so a
    // same-frame consumer can declare a Sampled read (external imports dedup by
    // physical handle, so this returns the id DeclareForView created — one
    // declared RAW edge orders the consumer after the mirror world pass). Invalid
    // when the view's reflection isn't ready this frame.
    ::GameEngine::Rendering::RenderGraph::RGTexture ImportForSampling(
        ::GameEngine::Rendering::RenderGraph::RGFrame& frame, ::GameEngine::Rendering::ViewId viewId) const;

private:
    friend struct OceanPlanarReflectionTestAccess;
    class MirrorCull;

    // Allocate the mirror's persistent reflection view + camera, configured to
    // receive extraction submissions but skip the active pipeline.
    void EnsureView(Engine::Renderer::RenderServices& rs, Mirror& mirror, ::GameEngine::Rendering::ViewId source,
                    ::GameEngine::Rendering::RenderLayerMask renderLayerMask, uint64_t worldId);

    // (Re)create the mirror's scaled colour target (and the shared sampler) when
    // the size changes.
    bool EnsureColorTexture(::GameEngine::Rendering::IDevice& device, Mirror& mirror, uint32_t width,
                            uint32_t height);

    // Releases the mirror of a released main view (ViewRegistry::RegisterViewReleased). The release of the
    // mirror's own hidden view calls this again with that id, which keys no mirror.
    void ReleaseView(::GameEngine::Rendering::ViewId viewId);
    void ReleaseMirror(Mirror& mirror);

    // Build the mirrored camera from the main camera by reflecting across the
    // horizontal plane y = seaLevel (position + orientation), keeping the main
    // projection. viewProj is recomputed so culling + the world pass agree.
    static ::GameEngine::Rendering::CameraData MakeMirroredCamera(
        const ::GameEngine::Rendering::CameraData& main, float seaLevel);

    // A unit plane normal through the reflected eye. Zero lets the full capture draw.
    static Mathematics::Vector3 DrawPlane(const Rendering::CameraData& main, const OceanParamsGPU& params,
                                          const OceanClipSim& clip, const OceanAnchor& anchor,
                                          uint32 width, uint32 height, bool letterboxed);

    ::GameEngine::Rendering::IDevice* m_Device = nullptr;
    Engine::Renderer::RenderServices* m_RenderServices = nullptr;

    ::GameEngine::Rendering::SamplerHandle m_Sampler;
    // Boxed so each mirror's names keep their address while the map grows.
    FlatMap<::GameEngine::Rendering::ViewId, std::unique_ptr<Mirror>> m_MirrorsByView;
    // The registration of the mirrors as derived cull views (EnsureCullViewProvider).
    ScopedSubscription m_CullViewProvider;
    // Releases a view's mirror when the view is released; made at the first mirror.
    ScopedSubscription m_ViewReleased;
};

} // namespace GameEngine::Ocean
