// Camera + view registries and persistent per-view state, extracted from
// RenderServices (A1.2). Owns bookkeeping only: anything that blends view
// state with device writes, world lights, draw-builder queries, or spine
// values stays on RenderServices and reads through this object. RenderServices
// owns it BY VALUE (rs.Views()). AllocateView and ReleaseView move the view
// list, also mid-frame: a reference from GetViews or FindViewDesc is valid
// until the next add or release. Code that can reach an add or a release
// while it reads a view keeps the view id or a copy (RenderPipelineInstance::Declare).

#pragma once

#include "Rendering/Camera/CameraTypes.h"                // CameraData/Info, ViewDesc, ViewClearConfig, ViewTargets
#include "Rendering/Core/Device.h"                // IDevice, BufferHandle, kMaxSupportedFramesInFlight
#include "Engine/Rendering/AntiAliasing.h"        // AntiAliasingMode, jitter primitives
#include "Rendering/Core/Handle.h"                // TextureHandle, SamplerHandle
#include "Rendering/Core/RenderGraph/RGFrame.h"   // RGTexture, RGFrameStamp
#include "Rendering/Materials/Shader/ShaderVariantKey.h" // MaterialKeyword
#include "Engine/Rendering/CameraAspectRatio.h"   // ViewLetterbox, PixelPerfectViewState
#include "Engine/Rendering/DrawCommand.h"         // DrawCommand
#include "Engine/Rendering/DepthPassTypes.h"      // DepthPassType
#include "Engine/Rendering/ParallaxReliefDepth.h" // ReliefDepthSource
#include "Engine/Rendering/PrepassTestedHeadSet.h"
#include "Components/Rendering/PostProcessVolume.h" // kDefaultManualExposureEv
#include "Components/Rendering/ExposureCompensationCurve.h"
#include "Engine/Rendering/PostProcessSettings.h" // PostProcessSettings
#include "Engine/Rendering/VolumetricFogTypes.h"  // VolumetricFogLocalVolume
#include "Types/FlatMap.h"
#include "Types/ScopedSubscription.h"
#include "Types/Types.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace GameEngine::Engine::Renderer
{

// Floor for any render scale, per-view or engine default. Below this the
// internal extent is too small for the post chain's fixed-radius kernels to
// stay meaningful and the upscale stops resembling the native image.
inline constexpr float kMinRenderScale = 0.25f;

// Ceiling: above 1.0 the split renders the world SUPERSAMPLED (SSAA) and the
// crossing filters back down. 2.0 = 4x the fill/shading cost — the practical
// limit before memory and bandwidth make it a footgun. Dynamic resolution
// stays <= 1.0 (its controller clamps its own MaxScale); only the fixed path
// supersamples.
inline constexpr float kMaxRenderScale = 2.0f;

// A render scale within this of 1.0 is treated as native: the split is skipped
// entirely so scale 1.0 is byte-identical to the pre-split path.
inline constexpr float kRenderScaleNativeEpsilon = 0.005f;

/// What a scene load does to the drawn world of the views that follow a world's active camera
/// (ViewRegistry::HoldActiveCameraViewsWorld).
enum class WorldDrawingHold : uint8
{
    None,   ///< The views draw the world as the camera says.
    Paused, ///< The views draw no world (ViewDesc::worldPaused).
    Hidden, ///< The views draw the world unseen (ViewDesc::worldHidden).
};

class ViewRegistry
{
public:
    // Per-camera exposure (the camera's sensor). Published from the rendered-camera sites (the editor
    // Game tab via GameViewController, and the Player) using Engine::Renderer::ToCameraExposure, and
    // consumed by the per-view post-process resolve so a camera-driven view exposes from its own camera
    // rather than the spatial volume. Mode is Components::ExposureMode as int32.
    struct CameraExposure
    {
        int32 Mode = 3; // 3 = Auto
        float32 Exposure = 1.0f;
        float32 ManualExposureEV = Components::kDefaultManualExposureEv;
        float32 ExposureCompensation = 0.0f;
        float32 Aperture = 16.0f;
        float32 ShutterTime = 0.01f;
        float32 Iso = 100.0f;
        float32 AutoExposureMinEv = Components::kDefaultAutoExposureMinEv;
        float32 AutoExposureMaxEv = 18.0f;
        float32 AutoExposureSpeedUp = 1.0f;
        float32 AutoExposureSpeedDown = 3.0f;
        int32 AutoExposureMeter = 0; // Components::ExposureMeter as int32; 0 = Picture
        // Components::Camera::AutoExposureCompensationCurve; the resolve samples it per view per frame.
        ::GameEngine::Math::Curve AutoExposureCompensationCurve = Components::DefaultExposureCompensationCurve();
        // Lens focus for physical DoF: focus-plane distance in world units, the
        // focal length ToCameraExposure derives from the camera's FovY, and the
        // sensor/gate height the derivation (and CoC-to-pixel scale) used.
        float32 FocusDistance = 10.0f;
        float32 FocalLengthMm = 20.78f;
        float32 SensorHeightMm = 24.0f;
        int32 ApertureBladeCount = 7;
        float32 ApertureRoundness = 1.0f;
        float32 ApertureRotation = 0.0f;
        float32 AnamorphicSqueeze = 1.0f;
        int32 FocusDebugMode = 0;
        float32 FocusDebugAlpha = 0.5f;
    };

    // Per-view shadow state set by ShadowMapNode during pipeline build. Only the
    // comparison sampler lives here: it is engine-lifetime state that the world
    // pass and the ocean god-ray overlay both bind. The cascade ARRAY is
    // deliberately absent — that texture is pool-owned and frame-local, so a
    // persistent copy of it would be a handle that outlives its image on any
    // frame the cascade arm does not import. Consumers take the array from this
    // frame's render-graph import or from the frame-stamped feature cache.
    struct ViewShadowResources
    {
        Rendering::SamplerHandle shadowSampler;
    };

    using PerFrameLightBuffers =
        std::array<Rendering::BufferHandle, Rendering::IDevice::kMaxFrameRingDepth>;

    // Persistent per-view state, created on first touch and destroyed AS A UNIT
    // by ReleaseView — one erase point instead of scattered per-map erases (the
    // scattered form let m_WorldColorResolveOverrideByView leak: it had no
    // view-removal erase at all). The frame half lives in RenderServices'
    // ViewFrameRG: those values are RGFrame-local ids that die with their frame.
    struct PerViewResources
    {
        // Forward DrawCommand stream. Producers append during the emit step;
        // the world pass execute lambda walks it and records draws. Contents
        // are frame-scoped (cleared in BeginWorldDrawFrame); capacity persists.
        std::vector<DrawCommand> ForwardCommands;
        // Alpha-blended contributor draws that must execute after late surface
        // features (ocean/refraction) instead of being captured into them.
        std::vector<DrawCommand> LateForwardCommands;
        // Render-graph textures the ForwardCommands sample descriptor-direct
        // (EmitForwardSampledRead). AddWorldPassForView declares each as a
        // SampledVertex read so the writing sim orders before the draw and the
        // image returns to ShaderReadOnly. RGTexture ids are frame-local, so
        // the lifetime contract is strict: cleared with the command stream,
        // and consumed only when the frame identity stamped at emit time
        // matches the declaring frame (a foreign frame must not read them).
        std::vector<Rendering::RenderGraph::RGTexture> ForwardSampledRG;
        // Render-graph buffers the view's world draws consume as indirect args /
        // index / vertex-stage SSBOs (EmitForwardSampledBufferRead). A GPU-driven
        // node (CBT terrain, terrain grass) whose draw reads its own compute
        // pass's outputs registers them here with the access scope the draw
        // needs (Indirect for the arg buffer, Storage for the vertex/index
        // streams); AddWorldPassForView declares each so the producing compute
        // pass orders before the draw and lands the buffer barrier. Cleared with
        // the command stream. Each entry carries the frame it was imported into:
        // nodes emit from their own declaring frame, which need not be the frame
        // ForwardSampledFor stamps. An entry whose draws carry prepass heads
        // (ForwardBufferReaders::WorldPassAndPrepass) is declared by the view's
        // phase-A camera prepass too.
        struct ForwardSampledBuffer
        {
            Rendering::RenderGraph::RGBuffer Buffer{};
            Rendering::RenderGraph::RGBufferRead Access =
                Rendering::RenderGraph::RGBufferRead::Storage;
            Rendering::RenderGraph::RGFrameStamp For;
            ForwardBufferReaders Readers = ForwardBufferReaders::WorldPass;
        };
        std::vector<ForwardSampledBuffer> ForwardSampledBufferRG;
        Rendering::RenderGraph::RGFrameStamp ForwardSampledFor;
        // Forward draws of this frame that write their own depth
        // (ForwardDrawDepth::ColourPass). Non-zero keeps the view's world depth
        // writable under a prepass. Cleared with the command stream.
        uint32_t ForwardDrawsWritingDepth = 0;
        // Depth DrawCommand streams indexed by static_cast<size_t>(DepthPassType) —
        // sized by DepthPassType::Count so adding a pass type can't overflow it.
        // TransmittanceCascade has no contributor commands (glass draws come from
        // the entity bucketer), so its slot stays empty. Same lifetime as above.
        std::array<std::vector<DrawCommand>, static_cast<size_t>(DepthPassType::Count)>
            DepthCommands;
        // Prepass heads of ForwardDrawDepth::PrepassNonOccluding draws. The non-occluding prepass
        // draws them after DepthResolve; when it was not declared for the view this frame
        // (NonOccludingPrepassDeclared false at execution), the camera prepass draws them.
        // Same lifetime as the forward command stream.
        std::vector<DrawCommand> NonOccludingPrepassHeads;
        bool NonOccludingPrepassDeclared = false;

        ViewLetterbox Letterbox{}; // .active == false => no letterboxing
        // True after SetViewLetterbox logged a refused box, until it stores a box with an area or an inactive box.
        bool EmptyLetterboxLogged = false;
        // World-pass winding flip (planar reflections). false = normal.
        bool WorldPassFlipY = false;
        // The Parallax steps debug view: the world pass draws height-mapped materials as the number
        // of height samples their relief march took (MaterialKeyword::ParallaxStepsView).
        bool ParallaxStepsView = false;
        PixelPerfectViewState PixelPerfect{}; // .Active == false => inactive
        // Internal-resolution render scale for this view, unset to follow the
        // engine default (RenderServices::GetDefaultRenderScale). Per-view
        // because the editor scales one viewport while its siblings stay
        // native, and a Game View tab and a Scene View pane share the frame.
        std::optional<float> RenderScale;

        // Keywords in effect for the view's world pass, updated every frame by
        // AddWorldPassForView. The execute lambda reads this at runtime so keyword
        // changes (e.g. pipeline load after pass creation) take effect immediately.
        // nullopt => no world pass has recorded keywords yet.
        std::optional<Rendering::MaterialKeyword> WorldPassKeywords;

        // Render-target height of the view's world pass, snapshotted at pass
        // declaration each frame. The SSE-budget LOD scale reads it at the
        // (earlier) scatter-registration point, so it is one frame stale
        // across a resize — imperceptible for LOD switch points. 0 = no world
        // pass yet; readers choose their own answer for it rather than sharing
        // one — the SSE-budget scale substitutes kLodSseFallbackViewportH, while
        // grass placement treats 0 as "size unknown" and applies no width floor.
        uint32_t WorldViewportHeight = 0;

        // Sample count of the world pass's color attachment; 0 until the view's first world pass.
        // RecordPausedViewWarmKeys reads it as "the view drew".
        uint32_t WorldColorSampleCount = 0;

        // The deforming-motion state this view last logged, as the value of the
        // producer's refusal enum (0 = producing); kDeformationMotionNotLogged
        // before the first line. The producer logs only when it changes.
        static constexpr uint8_t kDeformationMotionNotLogged = 0xFFu;
        uint8_t DeformationMotionLogged = kDeformationMotionNotLogged;

        // Clustered lights dropped in this view's latest LightUploadNode upload, and the episode
        // latch that keeps the overflow warning to one line until an upload fits the limit.
        uint32_t DroppedClusteredLights = 0;
        bool ClusteredLightOverflowWarned = false;

        // Attachment formats of the view's camera prepass (its depth target's format and sample
        // count), snapshotted when the prepass is declared and one frame stale the same way. A
        // forward producer pins its prepass head's pipeline at the earlier emit point and emits the
        // head only once the device has built that pipeline for these formats
        // (PipelineVariantCache::EnsureConcreteWarm). DepthFormat undefined = no prepass yet.
        Rendering::PipelineFormatKey PrepassFormatKey{};

        // Attachment formats of the view's opaque world pass (colour, the providers' extra colour
        // slices, depth), snapshotted at its declaration the same way. A forward producer that
        // re-interns a pipeline at emit requests its build for these formats on a worker and draws
        // only once the device has built it (PipelineVariantCache::EnsureConcreteWarm).
        // ColorCount 0 = no world pass and no paused frame yet (RecordPausedViewWarmKeys).
        Rendering::PipelineFormatKey WorldColorFormatKey{};
        // Where that world pass's parallax materials take their relief depth from, snapshotted with
        // it: the scene warm keys a parallax material's colour variant on it as the pass does.
        ReliefDepthSource WorldReliefDepthSource = ReliefDepthSource::NoPrepass;
        // The keywords that world pass drew its entities with, snapshotted with it and, unlike
        // WorldPassKeywords, kept across BeginFrame: the scene warm reads it outside the frame's
        // declaration window. nullopt = no world pass and no paused frame yet.
        std::optional<Rendering::MaterialKeyword> DeclaredWorldPassKeywords;
        // What a color pass of the view draws its materials with.
        struct ColorPassKey
        {
            Rendering::PipelineFormatKey Formats{};
            Rendering::MaterialKeyword Keywords = Rendering::MaterialKeyword::None;
        };
        // The passes that draw the materials the world pass leaves to them: the transmissive pass the glass, the
        // sorted pass the order-dependent blends. Snapshotted at their declaration, or by a paused view, and kept
        // across BeginFrame for the scene warm. nullopt = the world pass draws that class.
        std::optional<ColorPassKey> TransmissivePassKey;
        std::optional<ColorPassKey> SortedPassKey;
        // The Mask heads whose colour draw tests Equal against the camera prepass's depth, as the view's world
        // pass decided them last. Kept across frames: the world pass decides again only when an input changes.
        PrepassTestedHeadSet PrepassTestedHeads;

        // The light UBO that WriteViewLightBuffer wrote last. The world pass and the shader-graph
        // preview bind this buffer, so a pass never binds a slot that its frame did not write.
        Rendering::BufferHandle CurrentLightBuffer() const { return m_LightBuffers[m_LightSlot]; }
        // Makes `slot` the current slot and returns its buffer. Only WriteViewLightBuffer calls it:
        // it creates the buffer on demand and fills it.
        Rendering::BufferHandle& SelectLightBuffer(uint32_t slot)
        {
            m_LightSlot = slot;
            return m_LightBuffers[slot];
        }
        // Empties the light ring and returns its buffers, for the owner to destroy or forget.
        PerFrameLightBuffers TakeLightBuffers() { return std::exchange(m_LightBuffers, {}); }
        // True when a slot of the light ring holds a buffer.
        bool HasLiveLightBuffer() const
        {
            for (const auto& buf : m_LightBuffers)
                if (buf.IsValid())
                    return true;
            return false;
        }

    private:
        // Light UBO ring, IDevice::GetFrameRingDepth() deep: WriteViewLightBuffer fills one slot
        // inside an acquired frame while older frames still read theirs. Only the accessors above
        // reach it, so a reader binds only CurrentLightBuffer(). GPU-owned.
        PerFrameLightBuffers m_LightBuffers{};
        uint32_t m_LightSlot = 0;
    };

    // — camera registry —
    /// The registry copies `debugName` (may be null); the caller's string can change or go after the call.
    Rendering::CameraId AllocateCamera(const char* debugName);
    bool ReleaseCamera(Rendering::CameraId id); // refuses while a view references it
    /// The camera's matrices and its near distance and culling range, set together by the camera's owner.
    /// Culling, light and shadow code read the ranges here, never from the projection matrix.
    void SetCameraData(Rendering::CameraId id, const Rendering::CameraData& data,
                       const Rendering::CameraRanges& ranges);
    const Rendering::CameraData* FindCameraData(Rendering::CameraId id) const;
    /// Zero ranges for an unknown camera or one whose owner has not set them.
    Rendering::CameraRanges FindCameraRanges(Rendering::CameraId id) const;
    /// The ranges of the camera that view `viewId` looks through.
    Rendering::CameraRanges ResolveCameraRanges(Rendering::ViewId viewId) const;
    /// The main camera of world `worldId`: the one camera the sky's sun state, the sky-view LUT's
    /// altitude band and the world-level volume blend read. Among the views that draw the world (a view
    /// with world id 0 draws every world; `worldId` 0 asks for every world), take part this frame, draw
    /// through the active render pipeline and look through a registered camera, it is the camera of the first Game view
    /// in allocation order, else of the first EditorScene view. Previews and utility captures never count.
    /// Null when no such view exists.
    const Rendering::CameraData* FindMainCameraData(uint64 worldId) const;
    const std::vector<Rendering::CameraInfo>& GetCameras() const { return m_Cameras; }

    void SetViewpointCamera(Rendering::CameraId id) { m_ViewpointCamera = id; }
    Rendering::CameraId GetViewpointCamera() const { return m_ViewpointCamera; }

    void SetCameraVolumeLayers(Rendering::CameraId id, Rendering::RenderLayerMask volumeLayers);
    Rendering::RenderLayerMask GetCameraVolumeLayers(Rendering::CameraId id) const;
    bool HasCameraVolumeLayers(Rendering::CameraId id) const;
    void SetCameraExposure(Rendering::CameraId id, const CameraExposure& exposure);
    const CameraExposure* FindCameraExposure(Rendering::CameraId id) const;

    // — view registry (names unchanged from RenderServices) —
    /// The registry copies `debugName` (may be null); the caller's string can change or go after the call.
    Rendering::ViewId AllocateView(const char* debugName, Rendering::CameraId cameraId,
                                   Rendering::ViewPurpose purpose = Rendering::ViewPurpose::Game,
                                   Rendering::ViewParticipation participation =
                                       Rendering::ViewParticipation::Always);
    void RequestViewFrame(Rendering::ViewId id);
    void MarkViewExtracted(Rendering::ViewId id, uint64 frameIndex);
    void MarkWorldExtracted(uint64 worldId, uint64 frameIndex);
    // True when the view was included in its world's LATEST extraction pass.
    // World-relative on purpose: the editor renders on demand, so the global
    // frame counter advances past the last extraction on idle frames — a view
    // is stale only when extraction ran without it (activation raced past this
    // frame's extraction), never merely because the frame is quiet.
    bool IsViewExtractionCurrent(Rendering::ViewId id) const;
    // Destroys the view's per-view GPU and CPU state and erases its per-view settings, then calls each
    // view-released handler. Returns false, and calls no handler, for an unknown or released id.
    bool ReleaseView(Rendering::ViewId id);
    /// Valid until the next AllocateView or ReleaseView, which move the view list.
    const Rendering::ViewDesc* FindViewDesc(Rendering::ViewId id) const;
    /// Its elements are valid until the next AllocateView or ReleaseView, which move the view list.
    const std::vector<Rendering::ViewDesc>& GetViews() const { return m_Views; }
    Rendering::CameraData ResolveCameraData(Rendering::ViewId viewId) const;

    // — view release —
    /// Frees its owner's state for the released view: CPU state at once, GPU objects only through
    /// IDevice::DestroyBuffer and DestroyTexture, which defer the free past the frames in flight.
    using ViewReleasedHandler = std::function<void(Rendering::ViewId)>;
    /// ReleaseView calls each handler once per successful release, in registration order, after its own teardown of the
    /// view. Render thread only, no lock: register, drop and release there; a release can run inside a pipeline Declare.
    /// A handler may drop any subscription; a handler registered during a release is called from the next release.
    [[nodiscard]] ScopedSubscription RegisterViewReleased(ViewReleasedHandler handler);

    // — culling strategy selection —
    /// Receives each strategy that a view selects, so that the owner of its pipelines asks for them before
    /// the view's first culled frame.
    using CullingStrategySelectedHandler = std::function<void(const Rendering::ICullingStrategy&)>;
    /// SetViewCullingStrategy calls each handler once for a non-null strategy set on a known view that
    /// held no strategy or one of another type, in registration order. Render thread only, no lock. The
    /// subscription unregisters when destroyed.
    [[nodiscard]] ScopedSubscription RegisterCullingStrategySelected(CullingStrategySelectedHandler handler);

    // — derived cull views —
    /// A view whose camera is a function of another view's camera in the same frame (an ocean planar
    /// mirror of a pipeline view), and the camera its owner sets for it this frame.
    struct DerivedCullView
    {
        Rendering::ViewId View = 0;
        Rendering::CameraData Camera{};
    };
    /// Appends to `out` the views its module derives from `source` this frame, whose camera is `sourceCamera`.
    using DerivedCullViewProvider = std::function<void(
        const Rendering::ViewDesc& source, const Rendering::CameraData& sourceCamera, std::vector<DerivedCullView>& out)>;
    /// Registers the module that owns derived views (the ocean registers its planar mirrors); a feature that
    /// culls once per frame for every view (the CBT terrain) collects them, and neither names the other.
    /// Render thread only (pipeline Declare). The subscription unregisters when destroyed, also after the registry.
    [[nodiscard]] ScopedSubscription RegisterDerivedCullViews(DerivedCullViewProvider provider);
    /// Appends to `out` the views every registered provider derives from `source` this frame, each with the
    /// camera its owner sets for it (`sourceCamera` is the camera of `source`). Render thread only (pipeline Declare).
    void CollectDerivedCullViews(const Rendering::ViewDesc& source, const Rendering::CameraData& sourceCamera,
                                 std::vector<DerivedCullView>& out) const;

    // — per-view anti-aliasing (two-domain rule) —
    // Registered for the modes that need per-view AA state: the jittered ones
    // (TAA, FXAA) plus SMAA, which is spatial and leaves the offsets zero but
    // whose resolve node gates on the mode recorded here.
    // The registry's stored CameraData is the LOGIC domain and stays unjittered
    // forever: culling, LOD, cascade fitting, the CascadeShadowCache key
    // (exact-memcmp on viewProj), volumetric-fog reprojection, and picking all
    // read it via FindCameraData/ResolveCameraData and are correct by
    // construction. Jitter exists only in the RASTER domain: the per-view GPU
    // upload seams (depth prepass, world color, transmissive, ViewParams)
    // resolve through ResolveJitteredCameraData instead.
    struct ViewAntiAliasing
    {
        bool Enabled = false;
        // Which AA path owns this view, and what the resolve nodes gate on.
        // TAA rotates a Halton(2,3) sequence; TemporalFXAA rotates the
        // two-phase axis-alternating pair (TemporalFxaaJitterOffset); FXAA and SMAA
        // are unjittered and leave every offset below at zero.
        AntiAliasingMode Mode = AntiAliasingMode::TAA;
        uint32 SequenceLength = 8; // Halton cycle (TAA); TemporalFXAA uses its 2-phase pair
        uint32 Phase = 0;
        float JitterX = 0.0f; // texels, [-0.5, 0.5)
        float JitterY = 0.0f;
        float PrevJitterX = 0.0f;
        float PrevJitterY = 0.0f;
        // NDC-space offsets, frozen at the FIRST jittered resolve of each
        // frame and reused verbatim by every later seam. This is what makes
        // the depth prepass and the world pass rasterize with bit-identical
        // clip positions (the world depth-tests GreaterOrEqual against the
        // prepass) even if seams disagree about viewport extent sources
        // (letterbox sub-rect vs texture size).
        float NdcJitterX = 0.0f;
        float NdcJitterY = 0.0f;
        float PrevNdcJitterX = 0.0f;
        float PrevNdcJitterY = 0.0f;
        bool NdcFrozen = false;
        // Unjittered camera snapshots for the resolve's reprojection: Curr is
        // the frame being declared, Prev the previous rendered frame's.
        Rendering::CameraData CurrCamera{};
        Rendering::CameraData PrevCamera{};
        uint64 FrameStamp = ~0ull;
        // True once Prev* hold a real rendered frame's snapshot — the last
        // frame this view advanced, however long ago. A frame gap (OnDemand
        // lapse, hidden panel) does not invalidate reprojection: PrevCamera is
        // exactly the camera that rendered the surviving history. Whether that
        // history's physical still holds those texels is the render-graph
        // pool's freshness arm, not the camera pair's.
        bool PrevValid = false;
    };
    // `mode` selects the jitter generator (TAA Halton vs TemporalFXAA edge
    // walk, none for FXAA and SMAA) and is what the TemporalAA / TemporalFxaa
    // / Smaa nodes gate on. `sequenceLength` is only consulted for TAA;
    // TemporalFXAA forces its two-phase axis-alternating cycle, the spatial modes a
    // single phase. `enabled` false drops the
    // state entirely — the modes with no per-view state (Off, MSAA) register
    // nothing (UsesPerViewAntiAliasingState).
    void SetViewAntiAliasing(Rendering::ViewId id, bool enabled, AntiAliasingMode mode,
                             uint32 sequenceLength);
    const ViewAntiAliasing* FindViewAntiAliasing(Rendering::ViewId id) const;
    // Rotate the per-view jitter/camera-snapshot state to `frameIndex` (first
    // caller of a frame rotates; later callers are no-ops) and return it.
    // Null when the view registered no AA state.
    const ViewAntiAliasing* AdvanceViewAntiAliasing(Rendering::ViewId viewId, uint64 frameIndex);
    // Raster-domain resolve: ResolveCameraData + this frame's sub-pixel jitter
    // applied to proj/viewProj/viewProjRel (exact NDC offset; depth untouched —
    // see ApplyNdcJitter). Identical to ResolveCameraData when TAA is off.
    Rendering::CameraData ResolveJitteredCameraData(Rendering::ViewId viewId, uint64 frameIndex,
                                                    uint32 renderWidth, uint32 renderHeight);

    void SetViewCamera(Rendering::ViewId id, Rendering::CameraId cameraId);
    void SetViewRenderLayerMask(Rendering::ViewId id, Rendering::RenderLayerMask layers);
    void SetViewActiveRenderPipeline(Rendering::ViewId id, bool enabled);
    /// Declares that the view's owner schedules the view's color scatter itself through
    /// RenderServices::ScheduleBucketerDispatchesForView (ViewDesc::schedulesOwnScatter). Call it
    /// where the view is allocated: the frame's world scatter then skips the view's color slice.
    void SetViewSchedulesOwnScatter(Rendering::ViewId id);
    /// Pauses or resumes the world drawing of a view (ViewDesc::worldPaused). A paused view
    /// clears its output to its clear colour and keeps presenting the UI over it. A view that
    /// HoldActiveCameraViewsWorld holds paused stays paused.
    void SetViewWorldPaused(Rendering::ViewId id, bool paused);
    /// Makes the world pause of a view follow its world's active camera
    /// (ViewDesc::worldPauseFollowsActiveCamera).
    void SetViewWorldPauseFollowsActiveCamera(Rendering::ViewId id);
    /// Pauses or resumes the world drawing of each view of `worldId` whose pause follows its
    /// world's active camera. Views that HoldActiveCameraViewsWorld holds paused stay paused.
    void SetActiveCameraViewsWorldPaused(uint64 worldId, bool paused);
    /// Pauses or hides the world of each view of `worldId` whose pause follows its world's active
    /// camera, whatever camera is active and whatever its WorldDrawingPaused says, until a call with
    /// another hold. A view that starts to follow the world meanwhile is held too. When a pause ends,
    /// the views take the camera's own pause at the next extraction.
    void HoldActiveCameraViewsWorld(uint64 worldId, WorldDrawingHold hold);

    void SetViewWorldId(Rendering::ViewId id, uint64 worldId);
    void SetViewCullingStrategy(Rendering::ViewId id,
                                std::shared_ptr<Rendering::ICullingStrategy> strategy);

    void SetViewTargets(Rendering::ViewId id, Rendering::ViewTextureHandle color,
                        Rendering::ViewTextureHandle depth, Rendering::ViewTextureHandle resolve = 0,
                        Rendering::ViewClearConfig clear = Rendering::ViewClearConfig{});
    void SetViewClearConfig(Rendering::ViewId id, Rendering::ViewClearConfig clear);
    void ClearViewTargets(Rendering::ViewId id);

    /// The world passes use an active letterbox as their viewport and scissor. An active letterbox with a
    /// width or a height of 0 is refused: the view keeps no letterbox, and one error is logged for the view until
    /// it gets a letterbox with an area or an inactive one.
    void SetViewLetterbox(Rendering::ViewId id, ViewLetterbox letterbox);
    ViewLetterbox GetViewLetterbox(Rendering::ViewId id) const;
    void SetViewWorldPassFlipY(Rendering::ViewId id, bool enabled);
    bool GetViewWorldPassFlipY(Rendering::ViewId id) const;
    // PerViewResources::ParallaxStepsView: whether this view's world pass draws the Parallax steps
    // debug view instead of lit parallax materials.
    void SetViewParallaxStepsView(Rendering::ViewId id, bool shown);
    bool GetViewParallaxStepsView(Rendering::ViewId id) const;
    // PerViewResources::WorldColorSampleCount (0 until the view's first world pass).
    uint32 GetViewWorldColorSampleCount(Rendering::ViewId id) const;
    // PerViewResources::PrepassFormatKey (DepthFormat undefined until the view's first prepass).
    Rendering::PipelineFormatKey GetViewPrepassFormatKey(Rendering::ViewId id) const;
    // PerViewResources::WorldColorFormatKey (ColorCount 0 until the view's first world pass or paused frame).
    Rendering::PipelineFormatKey GetViewWorldColorFormatKey(Rendering::ViewId id) const;
    // PerViewResources::WorldReliefDepthSource (NoPrepass until the view's first world pass).
    ReliefDepthSource GetViewWorldReliefDepthSource(Rendering::ViewId id) const;
    // PerViewResources::DeclaredWorldPassKeywords (nullopt until the view's first world pass or paused frame).
    std::optional<Rendering::MaterialKeyword> GetViewDeclaredWorldPassKeywords(Rendering::ViewId id) const;
    // PerViewResources::WorldViewportHeight in pixels, after render scale (0 until the view's
    // first world pass). Callers converting a world size to a screen size need this paired with
    // the projection's Y scale; 0 means "not known yet" and must not be divided by.
    uint32 GetViewWorldViewportHeight(Rendering::ViewId id) const;
    /// Clustered lights dropped in the view's latest LightUploadNode upload (0 when none dropped).
    uint32 GetViewDroppedClusteredLights(Rendering::ViewId id) const;
    void SetViewPixelPerfect(Rendering::ViewId id, const PixelPerfectViewState& state);
    PixelPerfectViewState GetViewPixelPerfect(Rendering::ViewId id) const;
    // Per-view internal render scale. Pass std::nullopt to follow the engine
    // default; a value is clamped to [kMinRenderScale, kMaxRenderScale]
    // (above 1.0 = supersampling). Read the resolved
    // value through RenderServices::ResolveViewRenderScale, which folds in the
    // default — this pair is storage only.
    void SetViewRenderScale(Rendering::ViewId id, std::optional<float> scale);
    std::optional<float> GetViewRenderScale(Rendering::ViewId id) const;

    void SetViewPostProcessOverride(Rendering::ViewId viewId, const PostProcessSettings& settings);
    void ClearViewPostProcessOverride(Rendering::ViewId viewId);
    /// Copies `volumes` into the view's own local fog list, which the view reads instead of its world's list.
    /// `volumes` must not point into this list.
    void SetViewVolumetricFogVolumesOverride(Rendering::ViewId viewId,
                                             std::span<const VolumetricFogLocalVolume> volumes);
    void ClearViewVolumetricFogVolumesOverride(Rendering::ViewId viewId);

    // Pipeline sky pass will draw the backdrop for this view before the world pass.
    void MarkViewSkyBackdropScheduled(Rendering::ViewId viewId)
    {
        if (viewId != 0)
            m_SkyBackdropScheduledFrame.InsertOrAssign(viewId, m_FrameSerial);
    }
    bool IsViewSkyBackdropScheduled(Rendering::ViewId viewId) const
    {
        const uint64_t* scheduledFrame = m_SkyBackdropScheduledFrame.Find(viewId);
        return scheduledFrame != nullptr && *scheduledFrame == m_FrameSerial;
    }

    void SetViewShadowSampler(Rendering::ViewId viewId, Rendering::SamplerHandle shadowSampler)
    {
        std::unique_ptr<ViewShadowEntry>& entry = m_ViewShadowResources.GetOrInsert(viewId);
        if (!entry)
            entry = std::make_unique<ViewShadowEntry>();
        *entry = {{shadowSampler}, m_FrameSerial};
    }
    // The view's shadow resources set in this frame, or null. The pointer stays valid until the view is released.
    const ViewShadowResources* GetViewShadowResources(Rendering::ViewId viewId) const
    {
        const std::unique_ptr<ViewShadowEntry>* entry = m_ViewShadowResources.Find(viewId);
        return entry && (*entry)->SetInFrame == m_FrameSerial ? &(*entry)->Resources : nullptr;
    }

    /// The forced LOD level that returns a view to automatic LOD selection.
    static constexpr uint32_t kAutomaticLod = 0xFFFFFFFFu;

    // Per-view LOD force override (setter only; ResolveViewForceLOD stays on
    // RenderServices, blending this against the global force level).
    void SetViewForcedLOD(Rendering::ViewId viewId, uint32_t level)
    {
        if (level == kAutomaticLod)
            m_ViewForcedLOD.erase(viewId);
        else
            m_ViewForcedLOD[viewId] = level;
    }

    // — per-view resource storage (RenderServices internals + draw streams reach in here) —
    PerViewResources& PerView(Rendering::ViewId id) { return m_PerView[id]; }
    PerViewResources* FindPerView(Rendering::ViewId id)
    {
        const auto it = m_PerView.find(id);
        return it == m_PerView.end() ? nullptr : &it->second;
    }
    const PerViewResources* FindPerView(Rendering::ViewId id) const
    {
        const auto it = m_PerView.find(id);
        return it == m_PerView.end() ? nullptr : &it->second;
    }
    template <typename Fn>
    void ForEachPerView(Fn&& fn)
    {
        for (auto& [id, pv] : m_PerView)
        {
            (void)id;
            fn(pv);
        }
    }
    template <typename Fn>
    void ForEachPerView(Fn&& fn) const
    {
        for (const auto& [id, pv] : m_PerView)
        {
            (void)id;
            fn(pv);
        }
    }

    // Per-view override lookups for the effective-settings blenders and the LOD
    // resolver, all of which stay on RenderServices (they combine a registry
    // override with a world/global fallback). Null => no override for this view.
    const uint32_t* FindViewForcedLOD(Rendering::ViewId id) const
    {
        const auto it = m_ViewForcedLOD.find(id);
        return it == m_ViewForcedLOD.end() ? nullptr : &it->second;
    }
    const PostProcessSettings* FindViewPostProcessOverride(Rendering::ViewId id) const
    {
        const auto it = m_ViewPostProcessOverrides.find(id);
        return it == m_ViewPostProcessOverrides.end() ? nullptr : &it->second;
    }
    const std::vector<VolumetricFogLocalVolume>*
    FindViewVolumetricFogVolumesOverride(Rendering::ViewId id) const
    {
        const auto it = m_ViewVolumetricFogVolumesOverrides.find(id);
        return it == m_ViewVolumetricFogVolumesOverrides.end() ? nullptr : &it->second;
    }
    // One-shot per-view worldless-culling diagnostic: true the first time a view
    // is marked (the caller then logs), false thereafter.
    bool MarkWorldlessViewWarned(Rendering::ViewId id)
    {
        return m_WarnedWorldlessViews.insert(id).second;
    }

    // Device-destroys the GPU-owned members of one entry and resets them to
    // invalid; CPU-side fields are untouched (device teardown must not lose
    // view state). Asserts a live light buffer implies a live device.
    void DestroyPerViewGpuResources(PerViewResources& pv);

    // — frame + device hooks (called by RenderServices only) —
    // Per-frame per-view resets: OnDemand participation aging, the pipeline-view
    // flag sets, per-view WorldPassKeywords, and the per-view shadow-resource
    // map. Called from BeginWorldDrawFrame ONLY (exactly once per app frame,
    // sec 0a-A3-i) — never from the per-window BuildFrameGraph.
    void BeginFrame();
    // Set at RenderServices::Initialize; nulled WITH RenderServices::m_Device in
    // Shutdown (sec 0a-A2), not at DestroyAllPerViewGpuResources. The destructor
    // never touches the device.
    void SetDevice(Rendering::IDevice* device) { m_Device = device; }
    void DestroyAllPerViewGpuResources(); // device teardown; CPU state survives
    /// Drop every per-view GPU handle WITHOUT destroying it, for the in-place
    /// device rebuild: the buffers died with the old device, so destroying them
    /// would hand old handles to the new one. Zeroing is what the lazy create in
    /// WriteViewLightBuffer needs — its `!IsValid()` guard cannot fire while a
    /// handle from a dead device still reads valid. The per-view draw streams are
    /// emptied too: their recorded draws name the dead device's buffers and sets.
    void ForgetPerViewGpuResourcesAfterDeviceRebuild();

private:
    friend struct ViewRegistryTestAccess;

    // Sets the view's worldHidden, and its worldPaused while its world is held paused.
    void ApplyWorldHold(Rendering::ViewDesc& view) const;

    // Logical camera registry (shared across ECS and editor callers).
    std::vector<Rendering::CameraInfo> m_Cameras;
    Rendering::CameraId m_NextCameraId{1};
    // Viewpoint camera for camera-following detail systems (ocean LOD cascades).
    // 0 = follow each view's own camera. See SetViewpointCamera.
    Rendering::CameraId m_ViewpointCamera{0};

    // Logical view registry. Stays a std::vector — iteration order (= allocation
    // order) drives the per-view node loop and therefore pass declaration order.
    std::vector<Rendering::ViewDesc> m_Views;
    Rendering::ViewId m_NextViewId{1};
    // Each name lives in its own heap string, so the debugName of a ViewDesc or a CameraInfo stays
    // valid until the view or the camera is released.
    // Not a KeptViewNames: the caller gives the text at registration, the id is the whole key, and a camera is no view.
    FlatMap<Rendering::ViewId, std::unique_ptr<std::string>> m_ViewNames;
    FlatMap<Rendering::CameraId, std::unique_ptr<std::string>> m_CameraNames;
    // The worlds that HoldActiveCameraViewsWorld pauses or hides.
    struct HeldWorld
    {
        uint64 WorldId = 0;
        WorldDrawingHold Hold = WorldDrawingHold::None;
    };
    std::vector<HeldWorld> m_HeldWorlds;
    std::unordered_map<Rendering::ViewId, uint64> m_ViewExtractionFrames;
    std::unordered_map<uint64, uint64> m_WorldExtractionFrames;

    // Per-camera volume layers (every layer when absent).
    std::unordered_map<Rendering::CameraId, Rendering::RenderLayerMask> m_CameraVolumeLayers;
    // Per-camera exposure (absent => the view falls back to volume/world exposure).
    std::unordered_map<Rendering::CameraId, CameraExposure> m_CameraExposures;

    std::unordered_map<Rendering::ViewId, PerViewResources> m_PerView;
    // Per-view shadow resources (set by ShadowMapNode) and the frame that set them. An entry of an earlier frame
    // reads as absent, so the entries are kept across frames; ReleaseView erases a view's entry.
    struct ViewShadowEntry
    {
        ViewShadowResources Resources;
        uint64_t SetInFrame = 0;
    };
    FlatMap<Rendering::ViewId, std::unique_ptr<ViewShadowEntry>> m_ViewShadowResources;
    // Per-view force overrides (absent => use the global). Erased on ReleaseView.
    std::unordered_map<Rendering::ViewId, uint32_t> m_ViewForcedLOD;
    // Per-view override halves (world-fallback halves + the GetEffective* blenders
    // stay on RenderServices). Erased on ReleaseView.
    std::unordered_map<Rendering::ViewId, PostProcessSettings> m_ViewPostProcessOverrides;
    std::unordered_map<Rendering::ViewId, std::vector<VolumetricFogLocalVolume>>
        m_ViewVolumetricFogVolumesOverrides;
    // Per-view temporal-AA jitter + reprojection snapshots. Entry present only
    // while TAA is enabled for the view. Erased on ReleaseView.
    std::unordered_map<Rendering::ViewId, ViewAntiAliasing> m_ViewAntiAliasing;
    // The frame in which each view last scheduled the pipeline's sky backdrop; the view scheduled it this frame when
    // its entry holds m_FrameSerial. Kept across frames; ReleaseView erases a view's entry.
    FlatMap<Rendering::ViewId, uint64_t> m_SkyBackdropScheduledFrame;
    // The count of BeginFrame calls; a per-frame mark above holds the count of the frame that set it.
    uint64_t m_FrameSerial = 0;
    // One-shot per-view diagnostic set. Erased on ReleaseView.
    std::unordered_set<Rendering::ViewId> m_WarnedWorldlessViews;

    Rendering::IDevice* m_Device = nullptr; // never touched by the destructor (A2)

    // The view-released handlers in registration order. Shared-owned so a subscription's late unregister
    // touches only this block, never a destroyed registry (ScopedSubscription).
    struct ViewReleasedHandlers
    {
        std::vector<std::pair<uint64, ViewReleasedHandler>> Entries;
        uint64 NextHandle = 1;
    };
    std::shared_ptr<ViewReleasedHandlers> m_ViewReleasedHandlers = std::make_shared<ViewReleasedHandlers>();
    struct CullingStrategySelectedHandlers
    {
        std::vector<std::pair<uint64, CullingStrategySelectedHandler>> Entries;
        uint64 NextHandle = 1;
    };
    std::shared_ptr<CullingStrategySelectedHandlers> m_CullingStrategySelectedHandlers =
        std::make_shared<CullingStrategySelectedHandlers>();

    // The derived-cull-view providers. Shared-owned so a subscription's late unregister touches only
    // this block, never a destroyed registry (ScopedSubscription).
    struct DerivedCullViewProviders
    {
        std::vector<std::pair<uint64, DerivedCullViewProvider>> Entries;
        uint64 NextHandle = 1;
    };
    std::shared_ptr<DerivedCullViewProviders> m_DerivedCullViews = std::make_shared<DerivedCullViewProviders>();
};

} // namespace GameEngine::Engine::Renderer
