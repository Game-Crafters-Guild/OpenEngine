// ShadowMapRenderFeaturePasses.cpp
// All five shadow-map pass DECLARATION bodies for ShadowMapRenderFeature —
// the directional cascade + glass-tint families (design A1.1 §0 tier 2, slice
// S1) and the punctual area/spot/point families (slice S2) — relocated here from
// RenderServices. The feature that owns the shadow textures now declares the
// passes that write them. It reaches the shared RenderServices plumbing through
// the RenderServices& that Declare receives: the passkey-gated
// ImportShadowMapArrayRG / ImportTransmittanceShadowArrayRG / BuildShadowPassResources
// / Publish{Area,Spot,Point}Shadow — never a friend grant. Each pass exec lambda
// records via the free RecordDepthOnlyPass over a bundle from rs.MakeDepthDrawServices().
// Recording order and the read/write sets are identical to the
// former RenderServices bodies (§2): each pass records into the same frame at the
// same sequence position, so the RGSchedule hazard edges are invariant under
// "which class owns the method".
#include "Engine/Rendering/ShadowMapRenderFeature.h"

#include "Engine/Rendering/CascadeCacheLogFormat.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/RecomputeElision.h"
#include "Rendering/Core/ReverseZ.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <memory>
#include <optional>
#include <string>

#include "RenderServicesDetail.h"

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace ::GameEngine::Rendering;

namespace
{
// GE_SHADOW_STATIC_CACHE=0 forces the always-render baseline (the A/B lane
// and kill switch). Any other value (or unset) keeps static-scene cascade
// shadow caching ON — the standard GE_ flag idiom, flipped from review-gated
// default-OFF after the dual review's fixes landed and the runtime gates
// (bit-exact static parity, orbit/dynamic invalidation, tint family, zero
// validation errors) passed. Read once so the branch is stable for the
// process lifetime.
bool IsStaticShadowCacheEnabled()
{
    static const bool s_Enabled = []()
    {
        const char* env = std::getenv("GE_SHADOW_STATIC_CACHE");
        return !env || std::strcmp(env, "0") != 0;
    }();
    return s_Enabled;
}

// Cache-key view of the caster-reduction lane. Mirrors the file-local
// IsCasterReductionEnabled in ShadowMapRenderFeature.cpp (anonymous namespace
// there — same env var, same ON-unless-"0" semantics): the lane changes the
// cull planes and therefore the rendered caster set, so it is a content input.
bool CacheKeyCasterReductionLane()
{
    static const bool s_Enabled = []()
    {
        const char* env = std::getenv("GE_SHADOW_CASTER_REDUCTION");
        return !env || std::strcmp(env, "0") != 0;
    }();
    return s_Enabled;
}
} // namespace

// Each field changes the rasterized layer. Under the fit freeze the camera and the caster footprint are the cascade's
// snapshot of its last refit; with the freeze off, the view's camera and this frame's footprint. Contributor depth
// commands (terrain, ocean) have no epoch, so a slot that has them renders every frame.
CascadeRenderInputs ShadowMapRenderFeature::BuildCascadeCacheInputs(RenderServices& rs, ViewId viewId,
                                                                    const CascadeFrameData& fd, uint32_t cascadeIndex,
                                                                    uint64_t physicalId, uint32_t resolution,
                                                                    bool hasContributorCommands, bool fitFreeze,
                                                                    CascadeShadowCache& cache, uint32_t cacheSlot)
{
    CascadeRenderInputs in{};
    in.LightVP = fd.LightVP[cascadeIndex];
    in.LightVPRel = fd.LightVPRel[cascadeIndex];
    if (fitFreeze)
        in.CameraViewProj = fd.CullCameraViewProj[cascadeIndex];
    if (fd.CasterFootprintApplies[cascadeIndex])
        in.CasterFootprint = fd.CasterFootprint[cascadeIndex];
    in.RenderOriginSector = fd.RenderOriginSector;
    if (const auto* viewDesc = rs.Views().FindViewDesc(viewId))
    {
        in.WorldId = viewDesc->worldId;
        const CascadeShadowCache::CasterEpochs epochs = cache.TrackCasterChanges(viewId,
            cacheSlot, in.WorldId, rs.ReadShadowCasterChanges(in.WorldId), fd.LightVP[cascadeIndex], resolution);
        in.CasterEpoch = epochs.Content;
        in.DeformationEpoch = epochs.Deformation;
        in.StaticCasterEpoch = epochs.Static;
        in.Layers = viewDesc->ActiveRenderLayerMask();
        if (!fitFreeze && viewDesc->cameraId != 0)
        {
            if (const auto* cam = rs.Views().FindCameraData(viewDesc->cameraId))
                in.CameraViewProj = cam->viewProjRel;
        }
    }
    in.PhysicalId = physicalId;
    in.Resolution = resolution;
    in.NumCascades = fd.NumCascades;
    // EXACTLY the values the bucketer consumes (ViewLodPolicy::ShadowSlice): the
    // shadow bias, and the force level resolved with the per-view registry
    // override before the global.
    in.ShadowLODBias = rs.GetViewLodPolicy().ShadowLodBias();
    in.LODForceLevel = rs.ResolveViewForceLOD(viewId);
    {
        const ViewSseScales sse = rs.ComputeViewSseScales(viewId);
        in.SseThresholdToCoverage = sse.Default;
        in.SseThresholdToCoverageTight = sse.Tight;
        in.DensityToCoverage =
            ViewLodPolicy::DensityToCoverage(rs.Views().GetViewWorldViewportHeight(viewId), sse.DensityBudget);
        in.DensityToRadius = ViewLodPolicy::CascadeDensityToRadius(
            static_cast<uint8_t>(cascadeIndex),
            ShadowMapRenderFeature::WorldPerTexel(fd.OrthoHalfExtent[cascadeIndex], resolution), sse.DensityBudget);
        in.FarMatchPreset = static_cast<uint32_t>(rs.GetViewLodPolicy().GetFarMatchPreset());
    }
    // The mapping that seeded the rows those slices read. A switch rewrites
    // every row's switch points, so a retained cascade holds LOD picks the
    // camera pass no longer makes.
    in.SelectionMode =
        static_cast<uint32_t>(rs.GetMeshGPURegistry().GetLodSelectionMode());
    in.CasterReduction = CacheKeyCasterReductionLane();
    in.HasContributorDrawCommands = hasContributorCommands;
    return in;
}

void ShadowMapRenderFeature::Declare(Rendering::RenderGraph::RGFrame& frame, RenderServices& rs,
                                          const FeatureDeclareContext& ctx)
{
    m_CascadeDeclareFrameIndex = frame.FrameIndex();
    m_DeclaredCascadePassesThisFrame = 0;

    // Directional cascades + glass tint only when the view has a shadow-casting
    // directional light (the node's full branch). Depth cascades first, then the
    // glass-tint cascades: each tint reads the opaque cascade depth it follows
    // (read-only test), so the fixed cascade->tint order is what the schedule's
    // depth-write->depth-read edge relies on. Same order the node's two loops
    // produced pre-move.
    if (ctx.DirectionalLightDirWS)
    {
        // Motion round-robin plan first: every cascade pair's dirty class is
        // peeked (read-only) so the budget can be split across cascades BEFORE
        // any per-slot declare commits. The plan's DeferMask gates both loops
        // below — a deferred depth layer and its tint twin stay coherent.
        PlanCascadeMotionFrame(frame, rs, ctx);
        for (uint32_t c = 0; c < ctx.CascadeCount; ++c)
        {
            const std::string suffix = std::format("Cascade{}", c);
            const std::string& name = ctx.HasPassNames() ? ctx.PassName(suffix.c_str()) : suffix;
            DeclareCascadePass(frame, rs, ctx, c, name.c_str());
        }
        const Mathematics::Vector3 lightDirWS(ctx.DirectionalLightDirWS[0], ctx.DirectionalLightDirWS[1],
                                              ctx.DirectionalLightDirWS[2]);
        for (uint32_t c = 0; c < ctx.CascadeCount; ++c)
        {
            const std::string suffix = std::format("GlassTint{}", c);
            const std::string& name = ctx.HasPassNames() ? ctx.PassName(suffix.c_str()) : suffix;
            DeclareTransmittancePass(frame, rs, ctx, c, lightDirWS, name.c_str());
        }
        // Min/max pyramid over the cascade depth the loops above just wrote —
        // only PCSS reads it, so only PCSS pays for it, and it is always built
        // under PCSS: its lit proof is the only way a PCSS fragment skips the
        // filter, and building it is faster than not on every measured scene.
        // The gate is structural: a declined Declare emits no passes at all. It
        // is still CALLED when declined, so the pyramid's level count drops to 0
        // with it instead of going stale on a switch away from PCSS.
        // EFFECTIVE quality, not the requested one: PCSS silently degrades to
        // Poisson without bindless, on a stable-filtering device, and when MSM4
        // is requested but its moments are missing it promotes INTO PCSS. Gating
        // on the request would build a pyramid the shader never queries in the
        // first cases and skip one it wants in the last. A declined pyramid
        // starves the shader's own pyramidIdx >= 0 guard automatically:
        // with no pyramid declared this frame, BuildShadowDataGPU finds nothing
        // to publish and leaves the negative sentinel in place.
        // The shader reads the pyramid through bindless views only; the compat
        // profile's PCSS runs unaccelerated, so it builds none.
        const bool buildPyramid = ctx.ViewNeedsCascades && IsInitialized() &&
                                  rs.Textures().IsBindlessEnabled() &&
                                  ResolveEffectiveFilterQuality(rs, ctx.View) ==
                                      ShadowFilterQuality::PCSS;
        RenderGraph::RGTexture pyramidSrc{};
        uint32_t pyramidCascades = 0;
        float pyramidKernelTexels = 0.0f;
        if (buildPyramid)
        {
            // The import also ADOPTS, so it stays inside this gate: never a side
            // effect of an off pyramid.
            pyramidSrc = rs.ImportShadowMapArrayRG(frame, ctx.View, ctx.Seam);
            // The RENDERED cascade count bounds the pyramid, not the pipeline's
            // configured maximum. A light asking for fewer cascades leaves the
            // upper array layers unwritten, and reducing those costs a full
            // level chain per layer over undefined depth — waste charged
            // entirely to the arm whose cost the A/B is measuring. Same clamp
            // the motion planner applies to the same quantity.
            if (const CascadeFrameData* frameData = GetCachedFrameData(ctx.View))
            {
                pyramidCascades =
                    std::min({frameData->NumCascades, ctx.CascadeCount, kMaxShadowCascades});
                pyramidKernelTexels =
                    PcssWidestKernelTexels(ctx.View, *frameData, pyramidCascades);
            }
        }
        // Publish whatever Declare returned, invalid handle included, so the id
        // the world arm reads and the passes declared here always describe the
        // same decision. The world arm's Read on it is the only memory
        // dependency between the reduction and the fragment fetches, which reach
        // the pyramid bindlessly.
        rs.PublishPcssPyramid(ctx.Seam, frame, ctx.View,
                              m_MinMaxPyramid.Declare(frame, rs, ctx.View, pyramidSrc,
                                                      GetConfig().Resolution, pyramidCascades,
                                                      pyramidKernelTexels, buildPyramid));
    }

    // Punctual families are independent of the directional light: always
    // attempted, each no-ops unless its ctx snapshot is present. Declared in the
    // fixed area->spot->point order the node's no-light branch and the S1 full
    // branch's rs->Add* calls both produced — so recording order is unchanged.
    DeclareAreaPass(frame, rs, ctx);
    DeclareSpotPass(frame, rs, ctx);
    DeclarePointPasses(frame, rs, ctx);
}

void ShadowMapRenderFeature::PlanCascadeMotionFrame(Rendering::RenderGraph::RGFrame& frame,
                                                    RenderServices& rs,
                                                    const FeatureDeclareContext& ctx)
{
    namespace RenderGraph = Rendering::RenderGraph;
    const ViewId viewId = ctx.View;

    MotionFramePlan plan{};
    plan.FrameStamp = frame.FrameIndex();

    // Deferral requires the static-cache lane: its records define the retained
    // content the deferred slots keep sampling, and its under-draw feedback is
    // what stops a silently-short layer from being frozen. GE_SHADOW_STATIC_CACHE=0
    // (the always-render kill switch) therefore also disables the motion cap.
    // This scheduling policy is independent of contact-shadow enablement.
    const uint32_t cap = m_MotionCap;
    if (cap == 0 || !IsStaticShadowCacheEnabled() || !ctx.ViewNeedsCascades || !IsInitialized())
    {
        m_MotionPlanByView[viewId] = plan; // empty plan: nothing defers
        return;
    }

    // Mirror the declare sites' gates so a slot they would bail on is never
    // classified. Import (and adopt) FIRST: a pooled-physical change drops the
    // retained-layer records and content fits but keeps the frame data, and both
    // the peeks below and the later declares must see the post-adopt state.
    const RenderGraph::RGTexture shadowArr = rs.ImportShadowMapArrayRG(frame, viewId, ctx.Seam);
    const CascadeFrameData* frameData = GetCachedFrameData(viewId);
    if (!shadowArr.IsValid() || !frameData)
    {
        m_MotionPlanByView[viewId] = plan;
        return;
    }
    RenderGraph::RGTexture tintArr{};
    if (ctx.HasTransmissiveCaster)
        tintArr = rs.ImportTransmittanceShadowArrayRG(frame, viewId, ctx.Seam);
    const bool tintDeclares = ctx.HasTransmissiveCaster && tintArr.IsValid();

    const uint32_t numCascades =
        std::min({frameData->NumCascades, ctx.CascadeCount, kMaxShadowCascades});
    const uint32_t res = GetConfig().Resolution;
    const bool cascadeContrib = rs.HasDepthCommands(viewId, DepthPassType::ShadowCascade);
    const bool tintContrib =
        cascadeContrib || rs.HasDepthCommands(viewId, DepthPassType::TransmittanceCascade);
    const uint64_t depthPhys = static_cast<uint64_t>(frame.PhysicalTexture(shadowArr));
    const uint64_t tintPhys =
        tintDeclares ? static_cast<uint64_t>(frame.PhysicalTexture(tintArr)) : 0;

    const std::array<CascadeContentFit, kMaxShadowCascades>* fits = nullptr;
    if (const auto it = m_CascadeContentFit.find(viewId); it != m_CascadeContentFit.end())
        fits = &it->second;
    const std::array<CascadeContentFit, kMaxShadowCascades>* tintFits = nullptr;
    if (const auto it = m_TintContentFit.find(viewId); it != m_TintContentFit.end())
        tintFits = &it->second;

    // Classify each cascade PAIR: the tint twin samples through the SAME
    // ge_shadowVP as its depth layer, so the pair defers or renders as a unit
    // — a correctness cause on EITHER family cancels the pair's deferral (all
    // correctness classes render immediately, every time), and a Motion pair
    // may only defer when both families' retained content shares ONE fit
    // (ClassifyCascadePair's lockstep gate — the depth stamp bounds nothing
    // about a tint layer retained across a transmission-visibility gap).
    std::array<CascadeUpdateClass, CascadeMotionScheduler::kMaxCascades> classes{};
    std::array<uint64_t, CascadeMotionScheduler::kMaxCascades> staleness{};
    staleness.fill(CascadeMotionScheduler::kStalenessUnknown);
    // CasterDeformation only when no Motion pair carries a camera or fit cause.
    CascadeMotionSource source = CascadeMotionSource::CasterDeformation;
    for (uint32_t c = 0; c < numCascades; ++c)
    {
        const CascadeRenderInputs depthIn = BuildCascadeCacheInputs(
            rs, viewId, *frameData, c, depthPhys, res, cascadeContrib, m_FitFreezeEnabled,
            m_CascadeShadowCache, CascadeShadowCache::kDepthSlotBase + c);
        const DepthUnderDrawKind depthPending = rs.DepthUnderDraw().Peek(
            static_cast<uint32_t>(viewId), static_cast<uint8_t>(DepthPassType::ShadowCascade), c);
        const CascadeCacheDirtyCause depthCause = m_CascadeShadowCache.PeekCause(
            viewId, CascadeShadowCache::kDepthSlotBase + c, depthIn, depthPending);
        CascadeCacheDirtyCause tintCause{};
        bool lockstep = false;
        if (tintDeclares)
        {
            const CascadeRenderInputs tintIn = BuildCascadeCacheInputs(
                rs, viewId, *frameData, c, tintPhys, res, tintContrib, m_FitFreezeEnabled,
                m_CascadeShadowCache, CascadeShadowCache::kTintSlotBase + c);
            const DepthUnderDrawKind tintPending = rs.DepthUnderDraw().Peek(
                static_cast<uint32_t>(viewId),
                static_cast<uint8_t>(DepthPassType::TransmittanceCascade), c);
            tintCause = m_CascadeShadowCache.PeekCause(
                viewId, CascadeShadowCache::kTintSlotBase + c, tintIn, tintPending);
            lockstep = fits && tintFits && (*fits)[c].Valid && (*tintFits)[c].Valid &&
                       std::memcmp((*fits)[c].LightVP.Data(), (*tintFits)[c].LightVP.Data(),
                                   16 * sizeof(float)) == 0;
        }
        const CascadeCacheDirtyCause* pairTintCause = tintDeclares ? &tintCause : nullptr;
        classes[c] = ClassifyCascadePair(depthCause, pairTintCause, lockstep);
        if (IsCameraMotionPair(classes[c], depthCause, pairTintCause))
            source = CascadeMotionSource::Camera;
        if (fits && (*fits)[c].Valid)
            staleness[c] = frame.FrameIndex() - (*fits)[c].FrameStamp;
    }

    plan.DeferMask = m_MotionScheduler
                         .PlanFrame(static_cast<uint32_t>(viewId), numCascades, classes, staleness,
                                    cap, m_MotionMaxAge, source)
                         .DeferMask;
    m_MotionPlanByView[viewId] = plan;
}

bool ShadowMapRenderFeature::IsCascadeDeferredThisFrame(Rendering::ViewId viewId,
                                                        uint64_t frameStamp,
                                                        uint32_t cascadeIndex) const
{
    const auto it = m_MotionPlanByView.find(viewId);
    return it != m_MotionPlanByView.end() && it->second.FrameStamp == frameStamp &&
           cascadeIndex < 32 && ((it->second.DeferMask >> cascadeIndex) & 1u) != 0;
}

ShadowMapRenderFeature::StaticCasterLayerRG ShadowMapRenderFeature::ImportStaticCasterLayerRG(
    Rendering::RenderGraph::RGFrame& frame, ViewId viewId, uint32_t numCascades)
{
    ImportedStaticCasterLayer& imported = m_StaticCasterLayerByView.GetOrInsert(viewId);
    if (imported.ImportedFor.IsFor(frame))
        return imported.Layer;

    // One depth layer per cascade, of the cascade array's size. The layer copies need the transfer usage.
    Rendering::TextureDesc desc{};
    desc.width = GetConfig().Resolution;
    desc.height = GetConfig().Resolution;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = numCascades;
    desc.format = static_cast<uint32_t>(Rendering::TextureFormat::D32_FLOAT);
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::DepthStencil | Rendering::TextureUsage::TransferSrc |
                                       Rendering::TextureUsage::TransferDst);
    desc.sampleCount = 1;
    if (imported.PoolName.empty())
        imported.PoolName = "ShadowStaticLayers.View" + std::to_string(static_cast<uint32_t>(viewId));
    desc.debugName = imported.PoolName.c_str();
    imported.Layer = {};
    imported.Layer.Texture = frame.ImportPersistentTexture(imported.PoolName.c_str(), desc, &imported.Layer.Fresh);
    imported.ImportedFor.Stamp(frame);
    return imported.Layer;
}

ShadowMapRenderFeature::StaticCasterLayerRG ShadowMapRenderFeature::GetStaticCasterLayerRGForTests(
    const Rendering::RenderGraph::RGFrame& frame, Rendering::ViewId viewId) const
{
    const ImportedStaticCasterLayer* imported = m_StaticCasterLayerByView.Find(viewId);
    return imported && imported->ImportedFor.IsFor(frame) ? imported->Layer : StaticCasterLayerRG{};
}

Rendering::RenderGraph::RGPass ShadowMapRenderFeature::DeclareCascadePass(
    Rendering::RenderGraph::RGFrame& frame, RenderServices& rs, const FeatureDeclareContext& ctx,
    uint32_t cascadeIndex, const char* passName)
{
    namespace RenderGraph = Rendering::RenderGraph;
    const ViewId viewId = ctx.View;

    // The old activation predicate, evaluated at declaration (snapshotted).
    if (!ctx.ViewNeedsCascades)
        return {};
    if (!IsInitialized())
        return {};

    if (ctx.WorldAlreadyDeclared)
        Logger::Log::Error(
            "[RenderGraph] AddShadowCascadePassForView(view {}, cascade {}): the world pass already "
            "declared — a later cascade derives WAR (the world samples frame N−1 shadows); "
            "declare producers BEFORE the world pass",
            viewId, cascadeIndex);

    // Import (and adopt) before the cache reads below: on a pooled-physical change
    // the adopt drops the retained-layer records and content fits. It keeps the
    // frame data, so the cascade renders into the new physical on that frame.
    const RenderGraph::RGTexture shadowArr = rs.ImportShadowMapArrayRG(frame, viewId, ctx.Seam);
    if (!shadowArr.IsValid())
    {
        frame.NoteSkippedPass(passName, RenderGraph::RGFrame::RGSkippedPassState::MissingInput);
        return {};
    }

    const CascadeFrameData* frameData = GetCachedFrameData(viewId);
    if (!frameData || cascadeIndex >= frameData->NumCascades)
    {
        frame.NoteSkippedPass(passName, RenderGraph::RGFrame::RGSkippedPassState::MissingInput);
        return {};
    }

    const uint32_t res = GetConfig().Resolution;
    const Rendering::ViewDesc* viewDesc = rs.Views().FindViewDesc(viewId);
    const StaticCasterLayerRG staticLayer = viewDesc && KeepsStaticCasterLayer(*viewDesc, cascadeIndex)
                                                ? ImportStaticCasterLayerRG(frame, viewId, frameData->NumCascades)
                                                : StaticCasterLayerRG{};

    // Static-scene cascade cache (GE_SHADOW_STATIC_CACHE, default ON; =0
    // forces the always-render baseline): when
    // every content input matches the last settled render, skip the whole pass
    // — the pooled persistent layer already holds exactly what a re-render
    // would produce, and the world pass keeps sampling it through the import
    // above (the point-shadow L1a contract, cascade edition). Evaluated even
    // when disabled so the periodic stats measure the achievable hit rate; a
    // miss falls through to the normal declare and commits via OnRendered.
    const uint32_t cacheSlot = CascadeShadowCache::kDepthSlotBase + cascadeIndex;
    CascadeRenderInputs cacheIn = BuildCascadeCacheInputs(
        rs, viewId, *frameData, cascadeIndex,
        static_cast<uint64_t>(frame.PhysicalTexture(shadowArr)), res,
        rs.HasDepthCommands(viewId, DepthPassType::ShadowCascade), m_FitFreezeEnabled,
        m_CascadeShadowCache, cacheSlot);
    if (staticLayer.Texture.IsValid())
        cacheIn.StaticLayerId = static_cast<uint64_t>(frame.PhysicalTexture(staticLayer.Texture));
    if (cascadeIndex == 0)
        LogCascadeCacheStatsPeriodic(viewId, IsStaticShadowCacheEnabled(),
                                     rs.ReadShadowCasterContentVersion(cacheIn.WorldId));
    // Exec→declare feedback: consume what the last render of this slice did not
    // draw (async publish gate, empty-slice walk-skip, missing GPU content).
    // The cache decides if that dirties the record (MarkUnderDrew).
    m_CascadeShadowCache.MarkUnderDrew(
        viewId, cacheSlot,
        rs.DepthUnderDraw().Consume(static_cast<uint32_t>(viewId),
                                    static_cast<uint8_t>(DepthPassType::ShadowCascade), cascadeIndex));
    if (m_CascadeShadowCache
            .Evaluate(viewId, cacheSlot, frame.FrameIndex(), cacheIn, IsStaticShadowCacheEnabled(),
                      /*includeCameraInSettle=*/m_FitFreezeEnabled)
            .Skip)
    {
        // Cached skip: the retained content is byte-identical to the current
        // fit, so refresh its stamp — the motion scheduler's staleness input
        // measures drift, and provably-current content has none.
        if (const auto it = m_CascadeContentFit.find(viewId);
            it != m_CascadeContentFit.end() && it->second[cascadeIndex].Valid)
            it->second[cascadeIndex].FrameStamp = frame.FrameIndex();
        frame.NoteSkippedPass(passName, RenderGraph::RGFrame::RGSkippedPassState::Cached);
        return {};
    }
    // Motion round-robin deferral (GE_SHADOW_MOTION_CAP): the frame plan chose
    // to keep this cascade's retained layer for one more frame. No pass, no
    // OnRendered — the cache record and content fit keep describing the
    // retained content, and BuildShadowDataGPU samples it through that fit.
    if (IsCascadeDeferredThisFrame(viewId, frame.FrameIndex(), cascadeIndex))
    {
        frame.NoteSkippedPass(passName, RenderGraph::RGFrame::RGSkippedPassState::Deferred);
        return {};
    }

    // Cascade light VP as the camera, written at declaration. An orthographic light has no
    // eye: viewProjRel is the fit's rebased light VP in the main camera's sector, so
    // shadow_depth_shared.vert projects casters from small relative positions at any distance.
    auto cam = frame.AllocUpload<CameraData>();
    if (cam.Valid())
    {
        CameraData shadowCam{};
        shadowCam.view = kIdentity4x4;
        // No SetCameraEye: the vertex stage takes the camera axes from viewRel's rotation.
        shadowCam.viewRel = shadowCam.view;
        shadowCam.proj = kIdentity4x4;
        shadowCam.viewProj = frameData->LightVP[cascadeIndex];
        shadowCam.viewProjRel = frameData->LightVPRel[cascadeIndex];
        shadowCam.renderOriginSector[0] = frameData->RenderOriginSector.x;
        shadowCam.renderOriginSector[1] = frameData->RenderOriginSector.y;
        shadowCam.renderOriginSector[2] = frameData->RenderOriginSector.z;
        shadowCam.renderOriginSector[3] = static_cast<int32_t>(Mathematics::kWorldSectorSize);
        *cam.Ptr = shadowCam;
    }

    DepthOnlyPassParamsRG params{};
    params.ViewId = viewId;
    params.PassType = DepthPassType::ShadowCascade;
    params.SliceIndex = cascadeIndex;
    params.DepthBiasEnable = true;
    // Pancaking. A directional light's caster ray is infinite, so the cascade's
    // near plane is an arbitrary cut through the caster set rather than a real
    // bound — casters nearer the light clamp to the near depth instead of being
    // clipped away. Paired with the retired near cull plane in OnScheduleCulling:
    // culling admits them, this lets them rasterize. Punctual shadows do NOT set
    // this — nothing can sit behind a spot or point light, so their near plane is
    // a genuine bound.
    params.DepthClampEnable = true;
    params.RasterizationSamples = 1;
    params.ViewportWidth = res;
    params.ViewportHeight = res;
    params.Resources = rs.BuildShadowPassResources(ctx.Seam, frame, viewId, cam.Buffer, cam.Offset);

    // A cascade that keeps a static layer draws in one of the StaticCasterLayerMode modes.
    StaticCasterLayerMode staticMode = StaticCasterLayerMode::Full;
    std::optional<DepthOnlyPassParamsRG> referenceParams;
    if (staticLayer.Texture.IsValid())
    {
        // The test seam's one branch: log the cascade's newest check, and keep this frame's params for a reference
        // pass.
        if (m_VerifyStaticCasterLayers)
        {
            ResolveStaticLayerVerify(viewId, cascadeIndex);
            referenceParams = params;
        }
        // A fresh physical holds no earlier capture. Like InvalidateView for a fresh array, it starts the capture
        // delay over: the backoff measures how long one layer's key held.
        if (staticLayer.Fresh)
            m_CascadeShadowCache.DropStaticLayer(viewId, cacheSlot, CascadeCacheDirtyCause::PhysicalChanged);
        staticMode = m_CascadeShadowCache.EvaluateStaticLayer(viewId, cacheSlot, frame.FrameIndex(), cacheIn,
                                                              IsStaticShadowCacheEnabled());
    }

    RenderGraph::RGPass pass;
    if (staticMode == StaticCasterLayerMode::Full)
    {
        pass = DeclareCascadeDepthPass(frame, rs, ctx, shadowArr, cascadeIndex, cascadeIndex, passName,
                                       RenderGraph::RGLoadOp::Clear, std::move(params), cacheIn,
                                       /*commitsRender=*/true);
    }
    else
    {
        using CasterClass = Rendering::GPUDrawStreamBuilder::CasterClass;
        const std::string name(passName);
        if (staticMode == StaticCasterLayerMode::Capture)
        {
            DepthOnlyPassParamsRG staticParams = params;
            staticParams.DrawnCasterClass = CasterClass::Static;
            DeclareCascadeDepthPass(frame, rs, ctx, shadowArr, cascadeIndex, cascadeIndex, passName,
                                    RenderGraph::RGLoadOp::Clear, std::move(staticParams), cacheIn,
                                    /*commitsRender=*/false);
            // Each cascade copies to and from its own layer of the view's static layers.
            DeclareStaticLayerCopy(frame, (name + ".StaticCapture").c_str(), shadowArr, cascadeIndex,
                                   staticLayer.Texture, cascadeIndex, viewId, cacheSlot, cacheIn, /*captures=*/true);
            frame.MarkPersistentTextureInitialized(staticLayer.Texture);
        }
        else
        {
            DeclareStaticLayerCopy(frame, (name + ".StaticRestore").c_str(), staticLayer.Texture, cascadeIndex,
                                   shadowArr, cascadeIndex, viewId, cacheSlot, cacheIn, /*captures=*/false);
        }
        params.DrawnCasterClass = CasterClass::Dynamic;
        pass = DeclareCascadeDepthPass(frame, rs, ctx, shadowArr, cascadeIndex, cascadeIndex,
                                       (name + ".Dynamic").c_str(), RenderGraph::RGLoadOp::Load, std::move(params),
                                       cacheIn, /*commitsRender=*/true);
        if (referenceParams)
            DeclareStaticLayerVerify(frame, rs, ctx, shadowArr, cascadeIndex, name, std::move(*referenceParams),
                                     staticMode);
    }

    // The content fit commits at declare: BuildShadowDataGPU uploads it for this frame's receivers before any pass
    // executes. The cascade's passes prevent culling, so the layer is rasterized under exactly this fit.
    CascadeContentFit& cf = m_CascadeContentFit[viewId][cascadeIndex];
    cf.LightVP = frameData->LightVP[cascadeIndex];
    cf.LightVPRel = frameData->LightVPRel[cascadeIndex];
    cf.Sector = frameData->RenderOriginSector;
    cf.OrthoHalfExtent = frameData->OrthoHalfExtent[cascadeIndex];
    cf.DepthSpan = frameData->DepthSpan[cascadeIndex];
    cf.FrameStamp = frame.FrameIndex();
    cf.Valid = true;
    ++m_DeclaredCascadePassesThisFrame;
    return pass;
}

Rendering::RenderGraph::RGPass ShadowMapRenderFeature::DeclareCascadeDepthPass(
    Rendering::RenderGraph::RGFrame& frame, RenderServices& rs, const FeatureDeclareContext& ctx,
    Rendering::RenderGraph::RGTexture target, uint32_t targetLayer, uint32_t cascadeIndex, const char* passName,
    Rendering::RenderGraph::RGLoadOp load, DepthOnlyPassParamsRG params, const CascadeRenderInputs& cacheIn,
    bool commitsRender)
{
    namespace RenderGraph = Rendering::RenderGraph;
    RenderServices* rsPtr = &rs;
    const ViewId viewId = ctx.View;
    const uint32_t cacheSlot = CascadeShadowCache::kDepthSlotBase + cascadeIndex;
    return frame.AddPass(
        passName, Rendering::PassPhase::kEarlySetup,
        [&ctx, target, targetLayer, cascadeIndex, load](RenderGraph::RGPassBuilder& p)
        {
            // A2.4-P0-R: each directional depth cascade renders into its own array
            // layer with a self-contained exec (own viewport/scissor + per-draw
            // binds), so the 4 cascades record into workers concurrently.
            p.RecordInSecondary();
            // Builder runs synchronously inside AddPass — it MAY read ctx.
            if (ctx.SkinPaletteAtlas.IsValid())
                p.Read(ctx.SkinPaletteAtlas);
            else if (ctx.HasPendingSkinnedInstances)
                Logger::Log::Error(
                    "[RenderGraph] AddShadowCascadePassForView(view {}, cascade {}): skinned "
                    "instances pending but no SkinPaletteAtlas value is published — declare "
                    "ScheduleGpuSkinningAndRetarget(frame) BEFORE the cascade passes",
                    ctx.View, cascadeIndex);
            if (ctx.DrawStreamOrdering.IsValid())
                p.Read(ctx.DrawStreamOrdering, RenderGraph::RGBufferRead::Indirect);
            else if (ctx.HasPendingBucketerSlices)
                Logger::Log::Error(
                    "[RenderGraph] AddShadowCascadePassForView(view {}, cascade {}): buckets are "
                    "registered but no DrawStreamOrdering value is published — declare "
                    "ScheduleWorldBucketerDispatches(frame) BEFORE the cascade passes",
                    ctx.View, cascadeIndex);

            RenderGraph::RGAttachmentOps dops{};
            dops.Load = load;
            dops.Store = RenderGraph::RGStoreOp::Store;
            dops.Clear.Depth = Rendering::ReverseZ::kClearFar;
            // Per-layer attach: 2b-1 cell tracking keeps the four cascades from
            // self-serializing beyond their real hazards.
            p.AttachDepth(target, dops, RenderGraph::RGDepthAccess::ReadWrite,
                          RenderGraph::RGRange{.BaseLayer = targetLayer, .LayerCount = 1});
            // A declared cascade must actually clear+rasterize the persistent
            // layer. Culling it leaves reverse-Z uncleared (1.0 = fully
            // shadowed) which the static cache would then freeze.
            p.PreventCulling();
        },
        [this, rsPtr, params = std::move(params), viewId, cacheSlot, cacheIn,
         commitsRender](RenderGraph::RGContext& c) mutable
        {
            RecordDepthOnlyPass(c, std::move(params), rsPtr->MakeDepthDrawServices());
            // Settle stamp only: this records that the layer was actually
            // rasterized. The fit receivers use is committed at declare.
            if (commitsRender)
                m_CascadeShadowCache.OnRendered(viewId, cacheSlot, cacheIn);
        });
}

void ShadowMapRenderFeature::DeclareStaticLayerCopy(Rendering::RenderGraph::RGFrame& frame, const char* passName,
                                                    Rendering::RenderGraph::RGTexture src, uint32_t srcLayer,
                                                    Rendering::RenderGraph::RGTexture dst, uint32_t dstLayer,
                                                    ViewId viewId, uint32_t cacheSlot,
                                                    const CascadeRenderInputs& cacheIn, bool captures)
{
    namespace RenderGraph = Rendering::RenderGraph;
    frame.AddPass(
        passName, Rendering::PassPhase::kEarlySetup,
        [src, srcLayer, dst, dstLayer](RenderGraph::RGPassBuilder& p)
        {
            p.Read(src, RenderGraph::RGTextureRead::CopySrc,
                   RenderGraph::RGRange{.BaseLayer = srcLayer, .LayerCount = 1});
            p.Write(dst, RenderGraph::RGTextureWrite::CopyDst,
                    RenderGraph::RGRange{.BaseLayer = dstLayer, .LayerCount = 1});
            // No pass reads a captured layer in the frame that captures it.
            p.PreventCulling();
        },
        [this, src, srcLayer, dst, dstLayer, viewId, cacheSlot, cacheIn, captures](RenderGraph::RGContext& c)
        {
            c.Cmd->CopyTextureLayer(c.GetTexture(src), srcLayer, c.GetTexture(dst), dstLayer);
            if (captures)
                m_CascadeShadowCache.OnStaticLayerCaptured(viewId, cacheSlot, cacheIn);
        });
}

void ShadowMapRenderFeature::DeclareStaticLayerVerify(Rendering::RenderGraph::RGFrame& frame, RenderServices& rs,
                                                      const FeatureDeclareContext& ctx,
                                                      Rendering::RenderGraph::RGTexture shadowArr,
                                                      uint32_t cascadeIndex, const std::string& passName,
                                                      DepthOnlyPassParamsRG params, StaticCasterLayerMode mode)
{
    namespace RenderGraph = Rendering::RenderGraph;
    const ViewId viewId = ctx.View;
    const uint32_t res = GetConfig().Resolution;
    const size_t layerBytes = static_cast<size_t>(res) * res * sizeof(float);
    if (m_StaticLayerVerifyResolution != res)
    {
        DestroyStaticLayerVerifyRings(m_Device);
        m_StaticLayerVerifyResolution = res;
    }
    auto& rings = m_StaticLayerVerifyRings[cascadeIndex];
    if (!rings)
    {
        Rendering::BufferDesc slotDesc{};
        slotDesc.size = 2 * layerBytes;
        slotDesc.usage = static_cast<uint32_t>(Rendering::BufferUsage::TransferDst);
        slotDesc.memoryUsage = Rendering::BufferMemoryUsage::Readback;
        slotDesc.flags = Rendering::BufferCreateFlags::PersistentlyMapped;
        rings = std::make_unique<RenderGraph::PerViewReadbackRings<StaticLayerVerifyPayload>>(
            slotDesc, std::format("ShadowStaticLayerVerify.Cascade{}.View", cascadeIndex));
    }
    const std::string prefix = "StaticLayerVerify." + passName;
    Rendering::TextureDesc referenceDesc{};
    referenceDesc.width = res;
    referenceDesc.height = res;
    referenceDesc.depth = 1;
    referenceDesc.mipLevels = 1;
    referenceDesc.arrayLayers = 1;
    referenceDesc.sampleCount = 1;
    referenceDesc.format = static_cast<uint32_t>(Rendering::TextureFormat::D32_FLOAT);
    referenceDesc.usage = static_cast<uint32_t>(Rendering::TextureUsage::DepthStencil) |
                          static_cast<uint32_t>(Rendering::TextureUsage::TransferSrc);
    const RenderGraph::RGTexture reference = frame.CreateTexture((prefix + ".Reference").c_str(), referenceDesc);
    if (!reference.IsValid())
        return;
    params.DrawnCasterClass.reset();
    DeclareCascadeDepthPass(frame, rs, ctx, reference, 0, cascadeIndex, (prefix + ".Reference").c_str(),
                            RenderGraph::RGLoadOp::Clear, std::move(params), CascadeRenderInputs{},
                            /*commitsRender=*/false);

    const uint32_t cacheSlot = CascadeShadowCache::kDepthSlotBase + cascadeIndex;
    const StaticLayerVerifyPayload payload{frame.FrameIndex(), cascadeIndex, res, mode,
                                           m_CascadeShadowCache.LastStaticLayerDropCause(viewId, cacheSlot)};
    const Rendering::BufferHandle slot = rings->BeginWrite(m_Device, frame, viewId, payload);
    if (!slot.IsValid())
        return;
    frame.AddPass(
        (prefix + ".Readback").c_str(), Rendering::PassPhase::kEarlySetup,
        [shadowArr, reference, cascadeIndex](RenderGraph::RGPassBuilder& p)
        {
            p.Read(shadowArr, RenderGraph::RGTextureRead::CopySrc,
                   RenderGraph::RGRange{.BaseLayer = cascadeIndex, .LayerCount = 1});
            p.Read(reference, RenderGraph::RGTextureRead::CopySrc);
            p.PreventCulling();
        },
        [this, shadowArr, reference, cascadeIndex, slot, res, layerBytes, viewId](RenderGraph::RGContext& c)
        {
            c.Cmd->CopyTextureSubresourceToBuffer(c.GetTexture(shadowArr), 0, cascadeIndex, slot, res, res, 0, 0, 0, 0);
            c.Cmd->CopyTextureSubresourceToBuffer(c.GetTexture(reference), 0, 0, slot, res, res, 0, 0, layerBytes, 0);
            m_StaticLayerVerifyRings[cascadeIndex]->RecordResolve(viewId, c.Cmd, slot);
        });
}

std::optional<ShadowMapRenderFeature::StaticLayerVerifyResult>
ShadowMapRenderFeature::ResolveStaticLayerVerify(ViewId viewId, uint32_t cascadeIndex)
{
    if (cascadeIndex >= kMaxShadowCascades || !m_StaticLayerVerifyRings[cascadeIndex])
        return std::nullopt;
    const size_t texels = static_cast<size_t>(m_StaticLayerVerifyResolution) * m_StaticLayerVerifyResolution;
    m_StaticLayerVerifyTexels.resize(2 * texels);
    StaticLayerVerifyPayload payload{};
    if (!m_StaticLayerVerifyRings[cascadeIndex]->ReadNewestInto(m_Device, viewId, m_StaticLayerVerifyTexels.data(),
                                                                2 * texels * sizeof(uint32_t), &payload))
        return std::nullopt;
    const uint32_t* live = m_StaticLayerVerifyTexels.data();
    const uint32_t* reference = live + texels;
    StaticLayerVerifyResult result{};
    result.Frame = payload.Frame;
    result.Cascade = payload.Cascade;
    result.Mode = payload.Mode;
    result.LastDropCause = payload.LastDropCause;
    result.LiveHash = Hashing::Fnv1a64(live, texels * sizeof(uint32_t));
    result.ReferenceHash = Hashing::Fnv1a64(reference, texels * sizeof(uint32_t));
    const uint32_t farBits = std::bit_cast<uint32_t>(Rendering::ReverseZ::kClearFar);
    for (size_t i = 0; i < texels; ++i)
    {
        result.CoveredTexels += reference[i] != farBits ? 1u : 0u;
        if (live[i] == reference[i])
            continue;
        ++result.DifferingTexels;
        result.LargestDifference = std::max(
            result.LargestDifference, std::abs(std::bit_cast<float>(live[i]) - std::bit_cast<float>(reference[i])));
    }
    const std::string line = std::format(
        "[ShadowStaticLayer] verify frame {} view {} cascade {} mode {} lastdrop {} live {:016x} reference {:016x} "
        "differing {} largest {} covered {}",
        result.Frame, static_cast<uint32_t>(viewId), result.Cascade, StaticCasterLayerModeName(result.Mode),
        CascadeCacheDirtyCauseName(result.LastDropCause), result.LiveHash, result.ReferenceHash,
        result.DifferingTexels, result.LargestDifference, result.CoveredTexels);
    if (result.DifferingTexels != 0)
        Logger::Log::Warning("{}", line);
    else
        Logger::Log::Info("{}", line);
    return result;
}

Rendering::RenderGraph::RGPass ShadowMapRenderFeature::DeclareTransmittancePass(
    Rendering::RenderGraph::RGFrame& frame, RenderServices& rs, const FeatureDeclareContext& ctx,
    uint32_t cascadeIndex, const Mathematics::Vector3& lightDirWS, const char* passName)
{
    namespace RenderGraph = Rendering::RenderGraph;
    const ViewId viewId = ctx.View;

    if (!ctx.ViewNeedsCascades)
        return {};
    // Only pay for the glass-tint pass when this view actually has transmissive
    // CASTERS (derived with the batch keys, snapshotted into the ctx). Visible
    // glass that casts no shadow is dropped by the shadow cull, so its tint layer
    // would clear to exactly the 1x1 fallback's texel — the array and the four
    // passes buy nothing. Views without one never allocate the array or declare.
    if (!ctx.HasTransmissiveCaster)
        return {};
    if (!IsInitialized())
        return {};

    if (ctx.WorldAlreadyDeclared)
        Logger::Log::Error(
            "[RenderGraph] AddTransmittanceShadowCascadePassForView(view {}, cascade {}): the world "
            "pass already declared — the tint sample would read frame N-1; declare producers BEFORE "
            "the world pass",
            viewId, cascadeIndex);

    // The opaque cascade depth (read-only test target) + the glass tint colour
    // array. The depth import dedups by physical with the depth cascade arm's,
    // so reading it here forms the depth-write -> depth-read edge that orders
    // this pass AFTER the cascade depth pass.
    const RenderGraph::RGTexture shadowArr = rs.ImportShadowMapArrayRG(frame, viewId, ctx.Seam);
    const RenderGraph::RGTexture tintArr = rs.ImportTransmittanceShadowArrayRG(frame, viewId, ctx.Seam);
    if (!shadowArr.IsValid() || !tintArr.IsValid())
    {
        frame.NoteSkippedPass(passName, RenderGraph::RGFrame::RGSkippedPassState::MissingInput);
        return {};
    }

    const CascadeFrameData* frameData = GetCachedFrameData(viewId);
    if (!frameData || cascadeIndex >= frameData->NumCascades)
    {
        frame.NoteSkippedPass(passName, RenderGraph::RGFrame::RGSkippedPassState::MissingInput);
        return {};
    }

    const uint32_t res = GetConfig().Resolution;

    // Static-scene cache, tint family: the tint layer's content is a function
    // of the SAME inputs as the depth cascade (fit + camera + caster epoch)
    // plus its own pooled physical. Contributor pin: the tint depth-tests
    // read-only against the OPAQUE cascade layer, and contributor emitters
    // (terrain/ocean) only queue ShadowCascade commands — a tint-only
    // HasDepthCommands probe would be constant-false. Pin the tint whenever
    // EITHER family carries contributor commands, so cached tint can never
    // pair with fresher contributor-written opaque depth.
    const uint32_t cacheSlot = CascadeShadowCache::kTintSlotBase + cascadeIndex;
    const CascadeRenderInputs cacheIn = BuildCascadeCacheInputs(
        rs, viewId, *frameData, cascadeIndex,
        static_cast<uint64_t>(frame.PhysicalTexture(tintArr)), res,
        rs.HasDepthCommands(viewId, DepthPassType::ShadowCascade) ||
            rs.HasDepthCommands(viewId, DepthPassType::TransmittanceCascade),
        m_FitFreezeEnabled, m_CascadeShadowCache, cacheSlot);
    m_CascadeShadowCache.MarkUnderDrew(
        viewId, cacheSlot,
        rs.DepthUnderDraw().Consume(static_cast<uint32_t>(viewId),
                                    static_cast<uint8_t>(DepthPassType::TransmittanceCascade),
                                    cascadeIndex));
    if (m_CascadeShadowCache
            .Evaluate(viewId, cacheSlot, frame.FrameIndex(), cacheIn, IsStaticShadowCacheEnabled(),
                      /*includeCameraInSettle=*/m_FitFreezeEnabled)
            .Skip)
    {
        // Cached skip: the retained tint content is byte-identical to the
        // current fit — refresh its stamp so the pair-lockstep gate keeps
        // seeing matching content fits (mirrors the depth family).
        if (const auto it = m_TintContentFit.find(viewId);
            it != m_TintContentFit.end() && it->second[cascadeIndex].Valid)
            it->second[cascadeIndex].FrameStamp = frame.FrameIndex();
        frame.NoteSkippedPass(passName, RenderGraph::RGFrame::RGSkippedPassState::Cached);
        return {};
    }
    // Motion round-robin deferral: the tint twin follows its depth cascade's
    // defer decision (same DeferMask bit) — both sample through the ONE
    // ge_shadowVP, so the pair's retained content must stay in lockstep. The
    // plan phase already canceled the deferral if EITHER family carried a
    // correctness-class cause or the families' content fits desynced
    // (transmission-visibility gap).
    if (IsCascadeDeferredThisFrame(viewId, frame.FrameIndex(), cascadeIndex))
    {
        frame.NoteSkippedPass(passName, RenderGraph::RGFrame::RGSkippedPassState::Deferred);
        return {};
    }

    // Same cascade light VP as the depth pass — glass must rasterize to the exact
    // texels of the opaque depth it tests against, so it takes the identical
    // camera-relative treatment (viewProjRel + renderOriginSector).
    auto cam = frame.AllocUpload<CameraData>();
    if (cam.Valid())
    {
        CameraData shadowCam{};
        shadowCam.view = kIdentity4x4;
        // No SetCameraEye: the vertex stage takes the camera axes from viewRel's rotation.
        shadowCam.viewRel = shadowCam.view;
        shadowCam.proj = kIdentity4x4;
        shadowCam.viewProj = frameData->LightVP[cascadeIndex];
        shadowCam.viewProjRel = frameData->LightVPRel[cascadeIndex];
        shadowCam.renderOriginSector[0] = frameData->RenderOriginSector.x;
        shadowCam.renderOriginSector[1] = frameData->RenderOriginSector.y;
        shadowCam.renderOriginSector[2] = frameData->RenderOriginSector.z;
        shadowCam.renderOriginSector[3] = static_cast<int32_t>(Mathematics::kWorldSectorSize);
        // C1.5 caustic focusing: the tint fragment refracts the light through the
        // glass normal, so it needs the (caller-resolved, shadow-casting)
        // directional light's world direction.
        shadowCam.ShadowPass.x = lightDirWS.x;
        shadowCam.ShadowPass.y = lightDirWS.y;
        shadowCam.ShadowPass.z = lightDirWS.z;
        *cam.Ptr = shadowCam;
    }

    DepthOnlyPassParamsRG params{};
    params.ViewId = viewId;
    params.PassType = DepthPassType::TransmittanceCascade;
    params.SliceIndex = cascadeIndex;
    // Same bias as the opaque cascade so it CANCELS in the read-only compare: the
    // opaque depth was stored biased; biasing the glass test depth identically
    // makes the test glassDepth >= opaqueTrueDepth (no half-bias-band of
    // glass-behind-receiver leaking tint).
    params.DepthBiasEnable = true;
    // Clamp like the opaque cascade: the tint pass tests against that cascade's
    // depth, so a glass caster the opaque pass clamped in must be able to reach
    // the same texels rather than be clipped out of the comparison.
    params.DepthClampEnable = true;
    params.RasterizationSamples = 1;
    params.ViewportWidth = res;
    params.ViewportHeight = res;
    params.Resources = rs.BuildShadowPassResources(ctx.Seam, frame, viewId, cam.Buffer, cam.Offset);

    RenderServices* rsPtr = &rs;
    const RenderGraph::RGPass pass = frame.AddPass(
        passName, Rendering::PassPhase::kEarlySetup,
        [&ctx, shadowArr, tintArr, cascadeIndex](RenderGraph::RGPassBuilder& p)
        {
            // A2.4-P0-R: same self-contained RecordDepthOnlyPass exec as the depth
            // cascades (own viewport/scissor + per-draw binds), per-layer attach
            // isolation on both the tint color and the read-only depth.
            p.RecordInSecondary();
            if (ctx.SkinPaletteAtlas.IsValid())
                p.Read(ctx.SkinPaletteAtlas);
            else if (ctx.HasPendingSkinnedInstances)
                Logger::Log::Error(
                    "[RenderGraph] AddTransmittanceShadowCascadePassForView(view {}, cascade {}): "
                    "skinned instances pending but no SkinPaletteAtlas value is published — declare "
                    "ScheduleGpuSkinningAndRetarget(frame) BEFORE the cascade passes",
                    ctx.View, cascadeIndex);
            if (ctx.DrawStreamOrdering.IsValid())
                p.Read(ctx.DrawStreamOrdering, RenderGraph::RGBufferRead::Indirect);
            else if (ctx.HasPendingBucketerSlices)
                Logger::Log::Error(
                    "[RenderGraph] AddTransmittanceShadowCascadePassForView(view {}, cascade {}): "
                    "buckets are registered but no DrawStreamOrdering value is published — declare "
                    "ScheduleWorldBucketerDispatches(frame) BEFORE the cascade passes",
                    ctx.View, cascadeIndex);

            RenderGraph::RGAttachmentOps col{};
            col.Load = RenderGraph::RGLoadOp::Clear;
            col.Store = RenderGraph::RGStoreOp::Store;
            // RGB white = full transmission (no tint); A = 0 = no glass present (gates the caustic).
            col.Clear.Color = ColorLinear(1.0f, 1.0f, 1.0f, 0.0f);
            p.AttachColor(0, tintArr, col,
                          RenderGraph::RGRange{.BaseLayer = cascadeIndex, .LayerCount = 1});

            // Read-only test against the opaque cascade depth: keep it (Load),
            // never write it — the ReadOnly attach records StoreOp::None, so the
            // cascade the world pass samples later survives untouched.
            RenderGraph::RGAttachmentOps dops{};
            dops.Load = RenderGraph::RGLoadOp::Load;
            p.AttachDepth(shadowArr, dops, RenderGraph::RGDepthAccess::ReadOnly,
                          RenderGraph::RGRange{.BaseLayer = cascadeIndex, .LayerCount = 1});
        },
        [this, rsPtr, params = std::move(params), viewId, cacheSlot, cacheIn, cascadeIndex,
         lightVP = frameData->LightVP[cascadeIndex],
         frameStamp = frame.FrameIndex()](RenderGraph::RGContext& c) mutable
        {
            RecordDepthOnlyPass(c, std::move(params), rsPtr->MakeDepthDrawServices());
            m_CascadeShadowCache.OnRendered(viewId, cacheSlot, cacheIn);
            CascadeContentFit& cf = m_TintContentFit[viewId][cascadeIndex];
            cf.LightVP = lightVP;
            cf.FrameStamp = frameStamp;
            cf.Valid = true;
        });
    return pass;
}

Rendering::RenderGraph::RGPass ShadowMapRenderFeature::DeclareAreaPass(
    Rendering::RenderGraph::RGFrame& frame, RenderServices& rs, const FeatureDeclareContext& ctx)
{
    namespace RenderGraph = Rendering::RenderGraph;
    const ViewId viewId = ctx.View;

    // The ctx snapshot carries the area gate: no valid area light => decline (the
    // world table omits AreaShadowData and the fallback buffer covers the binding).
    if (!ctx.AreaShadow)
        return {};
    const AreaShadowFrameInfo& areaShadow = *ctx.AreaShadow;

    const uint32_t res = std::max(1u, ctx.PunctualResolution);

    if (ctx.WorldAlreadyDeclared)
        Logger::Log::Error(
            "[RenderGraph] AddAreaShadowPassForView(view {}): the world pass already declared — a "
            "later area pass derives WAR (the world samples frame N−1 shadows); declare "
            "producers BEFORE the world pass",
            viewId);

    // The per-view depth map. Frame-local ViewFrameRG makes the old
    // "if (!vfr.AreaShadowMap.IsValid())" dedup always-taken within one
    // declaration, so create unconditionally and publish write-only. The
    // persistence key (name) is unchanged, so the pooled physical persists across
    // frames exactly as before.
    Rendering::TextureDesc td{};
    td.width = res;
    td.height = res;
    td.depth = 1;
    td.mipLevels = 1;
    td.arrayLayers = 1;
    td.format = static_cast<uint32_t>(Rendering::TextureFormat::D32_FLOAT);
    td.usage = static_cast<uint32_t>(Rendering::TextureUsage::DepthStencil)
             | static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource);
    td.sampleCount = 1;
    const std::string mapName =
        "AreaShadowMap.View" + std::to_string(static_cast<uint32_t>(viewId));
    td.debugName = mapName.c_str();
    const RenderGraph::RGTexture areaMap = frame.ImportPersistentTexture(mapName.c_str(), td);
    if (!areaMap.IsValid())
        return {};
    // The world pass binds ge_areaShadowMap with these samplers; ensure they
    // exist before its table is built (mirrors the old arm's eager call).
    rs.GetAreaShadowSampler();

    // THE alloc the world pass's resolved table reads ("AreaShadowData") — written
    // here at declaration; host-coherent, no graph declaration.
    auto data = frame.AllocUpload<AreaShadowDataGPU>();
    if (data.Valid())
    {
        // The area map is a paraboloid around the light: the receiver reads the light's view alone, relative to
        // the receiver view's render origin.
        const Mathematics::Matrix4x4 lightViewRel = ComputeRebasedLightVP(
            areaShadow.lightView, Mathematics::Matrix4x4::Identity(), areaShadow.lightView,
            areaShadow.position,
            CameraRenderOriginSector(rs.Views().ResolveCameraData(viewId)));
        AreaShadowDataGPU d{};
        std::memcpy(d.areaShadowVP, lightViewRel.Data(), sizeof(d.areaShadowVP));
        d.areaShadowParams[0] = 1.0f;
        d.areaShadowParams[1] = static_cast<float>(areaShadow.packedLightIndex);
        d.areaShadowParams[2] = 0.0005f;
        d.areaShadowParams[3] = 0.02f;
        d.areaShadowParams2[0] = static_cast<float>(res);
        d.areaShadowParams2[1] = areaShadow.farPlane;
        d.areaShadowParams2[2] = areaShadow.lightSize;
        d.areaShadowParams2[3] = 0.0f;
        *data.Ptr = d;
    }
    rs.PublishAreaShadow(ctx.Seam, frame, viewId, areaMap, data);

    auto cam = frame.AllocUpload<CameraData>();
    if (cam.Valid())
    {
        CameraData shadowCam{};
        shadowCam.view = areaShadow.lightView;
        shadowCam.proj = areaShadow.lightProj;
        shadowCam.viewProj = areaShadow.lightVP;
        shadowCam.ShadowPass.w = -areaShadow.farPlane;
        SetCameraEye(shadowCam, areaShadow.position);
        *cam.Ptr = shadowCam;
    }

    DepthOnlyPassParamsRG params{};
    params.ViewId = viewId;
    params.PassType = DepthPassType::AreaShadow;
    params.SliceIndex = kAreaShadowCullingIndex;
    params.DepthBiasEnable = true;
    params.RasterizationSamples = 1;
    params.ViewportWidth = res;
    params.ViewportHeight = res;
    params.Resources = rs.BuildShadowPassResources(ctx.Seam, frame, viewId, cam.Buffer, cam.Offset);

    const std::string passName =
        "AreaShadow[View#" + std::to_string(static_cast<uint32_t>(viewId)) + "]";

    RenderServices* rsPtr = &rs;
    return frame.AddPass(
        passName.c_str(), Rendering::PassPhase::kEarlySetup,
        [&ctx, areaMap](RenderGraph::RGPassBuilder& p)
        {
            // A2.4-P0-R: self-contained RecordDepthOnlyPass exec over a dedicated
            // depth target — worker-recordable like the cascades.
            p.RecordInSecondary();
            if (ctx.SkinPaletteAtlas.IsValid())
                p.Read(ctx.SkinPaletteAtlas);
            else if (ctx.HasPendingSkinnedInstances)
                Logger::Log::Error(
                    "[RenderGraph] AddAreaShadowPassForView(view {}): skinned instances pending but "
                    "no SkinPaletteAtlas value is published — declare "
                    "ScheduleGpuSkinningAndRetarget(frame) BEFORE the area shadow pass",
                    ctx.View);
            if (ctx.DrawStreamOrdering.IsValid())
                p.Read(ctx.DrawStreamOrdering, RenderGraph::RGBufferRead::Indirect);
            else if (ctx.HasPendingBucketerSlices)
                Logger::Log::Error(
                    "[RenderGraph] AddAreaShadowPassForView(view {}): buckets are registered but no "
                    "DrawStreamOrdering value is published — declare "
                    "ScheduleWorldBucketerDispatches(frame) BEFORE the area shadow pass",
                    ctx.View);

            RenderGraph::RGAttachmentOps dops{};
            dops.Load = RenderGraph::RGLoadOp::Clear;
            dops.Store = RenderGraph::RGStoreOp::Store;
            dops.Clear.Depth = Rendering::ReverseZ::kClearFar;
            p.AttachDepth(areaMap, dops, RenderGraph::RGDepthAccess::ReadWrite);
            // No PreventCulling: the world pass's sampled Read anchors it.
        },
        [rsPtr, params = std::move(params)](RenderGraph::RGContext& c) mutable
        { RecordDepthOnlyPass(c, std::move(params), rsPtr->MakeDepthDrawServices()); });
}

Rendering::RenderGraph::RGPass ShadowMapRenderFeature::DeclareSpotPass(
    Rendering::RenderGraph::RGFrame& frame, RenderServices& rs, const FeatureDeclareContext& ctx)
{
    namespace RenderGraph = Rendering::RenderGraph;
    const ViewId viewId = ctx.View;

    if (!ctx.SpotShadow)
        return {};
    const SpotShadowFrameInfo& spotShadow = *ctx.SpotShadow;

    const uint32_t res = std::max(1u, ctx.PunctualResolution);

    if (ctx.WorldAlreadyDeclared)
        Logger::Log::Error(
            "[RenderGraph] AddSpotShadowPassForView(view {}): the world pass already declared — a "
            "later spot pass derives WAR (the world samples frame N−1 shadows); declare "
            "producers BEFORE the world pass",
            viewId);

    Rendering::TextureDesc td{};
    td.width = res;
    td.height = res;
    td.depth = 1;
    td.mipLevels = 1;
    td.arrayLayers = 1;
    td.format = static_cast<uint32_t>(Rendering::TextureFormat::D32_FLOAT);
    td.usage = static_cast<uint32_t>(Rendering::TextureUsage::DepthStencil)
             | static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource);
    td.sampleCount = 1;
    const std::string mapName =
        "SpotShadowMap.View" + std::to_string(static_cast<uint32_t>(viewId));
    td.debugName = mapName.c_str();
    const RenderGraph::RGTexture spotMap = frame.ImportPersistentTexture(mapName.c_str(), td);
    if (!spotMap.IsValid())
        return {};

    rs.GetSpotShadowSampler();

    auto data = frame.AllocUpload<SpotShadowDataGPU>();
    if (data.Valid())
    {
        // Relative to the receiver view's render origin, the frame of vPosRel and of the LightBuffer.
        const Mathematics::Matrix4x4 lightVPRel = ComputeRebasedLightVP(
            spotShadow.lightView, spotShadow.lightProj, spotShadow.lightVP,
            spotShadow.position,
            CameraRenderOriginSector(rs.Views().ResolveCameraData(viewId)));
        SpotShadowDataGPU d{};
        std::memcpy(d.spotShadowVP, lightVPRel.Data(), sizeof(d.spotShadowVP));
        d.spotShadowParams[0] = 1.0f;
        d.spotShadowParams[1] = static_cast<float>(spotShadow.packedLightIndex);
        d.spotShadowParams[2] = 0.0005f;
        d.spotShadowParams[3] = 0.02f;
        d.spotShadowParams2[0] = static_cast<float>(res);
        d.spotShadowParams2[1] = spotShadow.nearPlane;
        d.spotShadowParams2[2] = spotShadow.farPlane;
        d.spotShadowParams2[3] = 0.0f;
        *data.Ptr = d;
    }
    rs.PublishSpotShadow(ctx.Seam, frame, viewId, spotMap, data);

    auto cam = frame.AllocUpload<CameraData>();
    if (cam.Valid())
    {
        CameraData shadowCam{};
        shadowCam.view = spotShadow.lightView;
        shadowCam.proj = spotShadow.lightProj;
        shadowCam.viewProj = spotShadow.lightVP;
        SetCameraEye(shadowCam, spotShadow.position);
        *cam.Ptr = shadowCam;
    }

    DepthOnlyPassParamsRG params{};
    params.ViewId = viewId;
    params.PassType = DepthPassType::SpotShadow;
    params.SliceIndex = kSpotShadowCullingIndex;
    params.DepthBiasEnable = true;
    params.RasterizationSamples = 1;
    params.ViewportWidth = res;
    params.ViewportHeight = res;
    params.Resources = rs.BuildShadowPassResources(ctx.Seam, frame, viewId, cam.Buffer, cam.Offset);

    const std::string passName =
        "SpotShadow[View#" + std::to_string(static_cast<uint32_t>(viewId)) + "]";

    RenderServices* rsPtr = &rs;
    return frame.AddPass(
        passName.c_str(), Rendering::PassPhase::kEarlySetup,
        [&ctx, spotMap](RenderGraph::RGPassBuilder& p)
        {
            // A2.4-P0-R: self-contained RecordDepthOnlyPass exec over a dedicated
            // depth target — worker-recordable like the cascades.
            p.RecordInSecondary();
            if (ctx.SkinPaletteAtlas.IsValid())
                p.Read(ctx.SkinPaletteAtlas);
            else if (ctx.HasPendingSkinnedInstances)
                Logger::Log::Error(
                    "[RenderGraph] AddSpotShadowPassForView(view {}): skinned instances pending but "
                    "no SkinPaletteAtlas value is published — declare "
                    "ScheduleGpuSkinningAndRetarget(frame) BEFORE the spot shadow pass",
                    ctx.View);
            if (ctx.DrawStreamOrdering.IsValid())
                p.Read(ctx.DrawStreamOrdering, RenderGraph::RGBufferRead::Indirect);
            else if (ctx.HasPendingBucketerSlices)
                Logger::Log::Error(
                    "[RenderGraph] AddSpotShadowPassForView(view {}): buckets are registered but no "
                    "DrawStreamOrdering value is published — declare "
                    "ScheduleWorldBucketerDispatches(frame) BEFORE the spot shadow pass",
                    ctx.View);

            RenderGraph::RGAttachmentOps dops{};
            dops.Load = RenderGraph::RGLoadOp::Clear;
            dops.Store = RenderGraph::RGStoreOp::Store;
            dops.Clear.Depth = Rendering::ReverseZ::kClearFar;
            p.AttachDepth(spotMap, dops, RenderGraph::RGDepthAccess::ReadWrite);
        },
        [rsPtr, params = std::move(params)](RenderGraph::RGContext& c) mutable
        { RecordDepthOnlyPass(c, std::move(params), rsPtr->MakeDepthDrawServices()); });
}

void ShadowMapRenderFeature::DeclarePointPasses(Rendering::RenderGraph::RGFrame& frame,
                                                     RenderServices& rs,
                                                     const FeatureDeclareContext& ctx)
{
    namespace RenderGraph = Rendering::RenderGraph;
    const ViewId viewId = ctx.View;

    if (ctx.PointShadows.empty())
        return;

    // The atlas is a single 2D-array: budget slots × 6 cube faces = layers, all
    // at the atlas tile resolution (the High tier). A lower-tier slot renders into
    // the top-left tileRes² sub-rect of its full-resolution layer (max-res-with-
    // waste, design §4.2 alt (b)); one face per layer keeps per-layer RG isolation.
    const uint32_t budget = std::clamp(ctx.PointShadowBudget, 1u, kMaxPointShadowSlots);
    const uint32_t atlasRes = kPointAtlasTileResolution;
    const uint32_t atlasLayers = PointShadowAtlasLayerCount(budget);

    // Per-view log-on-change: the admitted slot set (count + each slot's tier /
    // tile resolution / surviving face count). A stable assignment logs once; a
    // tier flip shows a line — the hysteresis is verified by the lack of per-frame
    // spam under a slow dolly.
    {
        uint64_t declKey = 0xcbf29ce484222325ull; // FNV-1a over the slot config
        auto mix = [&declKey](uint64_t v) { declKey = (declKey ^ v) * 0x100000001b3ull; };
        mix(ctx.PointShadows.size());
        for (const PointShadowFrameInfo& fi : ctx.PointShadows)
        {
            const uint32_t faceCount =
                static_cast<uint32_t>(std::popcount(static_cast<uint32_t>(fi.faceMask & 0x3Fu)));
            mix((static_cast<uint64_t>(fi.shadowSlot) << 40) |
                (static_cast<uint64_t>(fi.tileResolution) << 8) | faceCount);
        }
        uint64_t& last = m_PointShadowDeclareState[viewId];
        if (last != declKey)
        {
            last = declKey;
            const float allocVramMB = static_cast<float>(atlasRes) * static_cast<float>(atlasRes) *
                                      4.0f * static_cast<float>(atlasLayers) / (1024.0f * 1024.0f);
            Logger::Log::Info("[PointShadow] view {} atlas {}x{} x{} layers ({:.1f} MB), {} of {} "
                              "slots shadowed:",
                              static_cast<uint32_t>(viewId), atlasRes, atlasRes, atlasLayers,
                              allocVramMB, ctx.PointShadows.size(), budget);
            for (const PointShadowFrameInfo& fi : ctx.PointShadows)
            {
                const uint32_t faceCount =
                    static_cast<uint32_t>(std::popcount(static_cast<uint32_t>(fi.faceMask & 0x3Fu)));
                // Committed coverage tier (from the resolved tile size), plus the
                // authored source tier (0=Inherit => coverage-driven, else pinned).
                const char* tierName = fi.tileResolution >= 1024u  ? "High"
                                       : fi.tileResolution >= 512u ? "Medium"
                                                                   : "Low";
                Logger::Log::Info("[PointShadow]   slot {} {} tier {}x{} (authored {}) rendered {}/6 "
                                  "faces (mask 0x{:x})",
                                  fi.shadowSlot, tierName, fi.tileResolution, fi.tileResolution,
                                  fi.resolutionTier, faceCount,
                                  static_cast<uint32_t>(fi.faceMask & 0x3Fu));
            }
        }
    }

    if (ctx.WorldAlreadyDeclared)
        Logger::Log::Error(
            "[RenderGraph] AddPointShadowPassesForView(view {}): the world pass already declared — "
            "later point passes derive WAR (the world samples frame N−1 shadows); declare "
            "producers BEFORE the world pass",
            viewId);

    Rendering::TextureDesc td{};
    td.width = atlasRes;
    td.height = atlasRes;
    td.depth = 1;
    td.mipLevels = 1;
    td.arrayLayers = atlasLayers;
    td.format = static_cast<uint32_t>(Rendering::TextureFormat::D32_FLOAT);
    td.usage = static_cast<uint32_t>(Rendering::TextureUsage::DepthStencil)
             | static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource);
    td.sampleCount = 1;
    td.flags = Rendering::TextureCreateFlags::ForceArrayView;
    const std::string mapName =
        "PointShadowAtlas.View" + std::to_string(static_cast<uint32_t>(viewId));
    td.debugName = mapName.c_str();
    const RenderGraph::RGTexture atlas = frame.ImportPersistentTexture(mapName.c_str(), td);
    if (!atlas.IsValid())
        return;

    rs.GetPointShadowSampler();

    // Upload the std430 slot SSBO array (budget entries; gaps left by an eviction
    // are zeroed and never indexed — no light's shadowSlot points at them).
    // 256 alignment covers minStorageBufferOffsetAlignment on all targets (Intel
    // reports 64+; 16 would under-align) and matches the light buffer upload.
    const uint64_t slotBytes = static_cast<uint64_t>(budget) * sizeof(PointShadowSlotGPU);
    const auto slotAlloc = frame.AllocUpload(slotBytes, 256);
    if (slotAlloc.Ptr)
    {
        auto* slots = static_cast<PointShadowSlotGPU*>(slotAlloc.Ptr);
        std::uninitialized_value_construct_n(slots, budget);
        const Mathematics::Vector3Int receiverSector = CameraRenderOriginSector(rs.Views().ResolveCameraData(viewId));
        for (const PointShadowFrameInfo& fi : ctx.PointShadows)
        {
            if (fi.shadowSlot < 0 || static_cast<uint32_t>(fi.shadowSlot) >= budget)
                continue;
            const uint32_t slot = static_cast<uint32_t>(fi.shadowSlot);
            PointShadowSlotGPU& s = slots[slot];
            for (uint32_t face = 0; face < kPointShadowFaceCount; ++face)
            {
                const Mathematics::Matrix4x4 faceVPRel = ComputeRebasedLightVP(
                    fi.lightView[face], fi.lightProj, fi.lightVP[face],
                    fi.position, receiverSector);
                std::memcpy(s.pointShadowVP[face], faceVPRel.Data(), sizeof(s.pointShadowVP[face]));
            }
            s.pointShadowParams[0] = 1.0f; // enabled
            s.pointShadowParams[1] = static_cast<float>(PointShadowSlotFaceLayer(slot, 0)); // baseLayer
            s.pointShadowParams[2] = 0.0005f;                // depth bias
            // Shared with the face-cull keep margin floor (kFaceCullMarginFloor >
            // kPointShadowNormalBias) so a normal-offset receiver never samples a
            // face S1 culled. Changing this bias moves that invariant — keep them tied.
            s.pointShadowParams[3] = kPointShadowNormalBias; // receiver normal bias
            s.pointShadowParams2[0] = static_cast<float>(fi.tileResolution);
            s.pointShadowParams2[1] = fi.nearPlane;
            s.pointShadowParams2[2] = fi.farPlane;
            s.pointShadowParams2[3] = PointShadowTileScale(fi.tileResolution); // tileRes/atlasRes
        }
    }
    rs.PublishPointShadow(ctx.Seam, frame, viewId, atlas, slotAlloc.Buffer, slotAlloc.Offset,
                          slotBytes);

    for (const PointShadowFrameInfo& fi : ctx.PointShadows)
    {
        // L1a: a cached (clean) light declares NO face passes; its persistent
        // atlas layers retain last render's depth and the SSBO slot above still
        // carries its VPs so receivers keep sampling. The GPU-cull scheduler
        // honours the same flag on the same idempotent assignment, so no
        // survivor-stat slice is scheduled for a skipped light either (M2a reads
        // "unknown", never a wrong zero).
        if (!fi.needsRender)
            continue;

        // Same guard as the SSBO write above: on the frame the budget shrinks
        // (config hot-reload), stale assignment slots >= the new budget would
        // attach atlas layers beyond the new budget*6 layer count.
        if (fi.shadowSlot < 0 || static_cast<uint32_t>(fi.shadowSlot) >= budget)
            continue;
        const uint32_t slot = static_cast<uint32_t>(fi.shadowSlot);
        const uint32_t tileRes = std::max(1u, fi.tileResolution);

        for (uint32_t face = 0; face < kPointShadowFaceCount; ++face)
        {
            // S1: a face the camera can never sample is not declared (no clear, no
            // depth pass). Its atlas layer keeps last frame's contents; the
            // one-face-per-fragment property guarantees no visible pixel reads it.
            if ((fi.faceMask & (1u << face)) == 0u)
                continue;

            // Unique (slot, face) atlas layer and GPU-cull / M2a-survivor key.
            const uint32_t globalSlice = PointShadowSlotFaceLayer(slot, face);

            auto cam = frame.AllocUpload<CameraData>();
            if (cam.Valid())
            {
                CameraData shadowCam{};
                shadowCam.view = fi.lightView[face];
                shadowCam.proj = fi.lightProj;
                shadowCam.viewProj = fi.lightVP[face];
                SetCameraEye(shadowCam, fi.position);
                *cam.Ptr = shadowCam;
            }

            DepthOnlyPassParamsRG params{};
            params.ViewId = viewId;
            params.PassType = DepthPassType::PointShadow;
            params.SliceIndex = globalSlice; // (slot,face) survivor key input (see PointShadowCullingIndex)
            params.DepthBiasEnable = true;
            params.RasterizationSamples = 1;
            // Sub-rect at the layer origin: the negative-viewport Y-flip composes in
            // tile-local space (VulkanCommandList flips within [0, tileRes]).
            params.ViewportX = 0;
            params.ViewportY = 0;
            params.ViewportWidth = tileRes;
            params.ViewportHeight = tileRes;
            params.Resources =
                rs.BuildShadowPassResources(ctx.Seam, frame, viewId, cam.Buffer, cam.Offset);

            const std::string passName = "PointShadow[View#" +
                                         std::to_string(static_cast<uint32_t>(viewId)) + ".Slot" +
                                         std::to_string(slot) + ".Face" + std::to_string(face) + "]";

            RenderServices* rsPtr = &rs;
            frame.AddPass(
                passName.c_str(), Rendering::PassPhase::kEarlySetup,
                [&ctx, atlas, slot, face, globalSlice](RenderGraph::RGPassBuilder& p)
                {
                    // A2.4-P0-R: each point face renders into its own atlas layer
                    // with a self-contained exec (tile-local viewport + per-draw
                    // binds) — the point-shadow arc's M2 fork-join slice.
                    p.RecordInSecondary();
                    if (ctx.SkinPaletteAtlas.IsValid())
                        p.Read(ctx.SkinPaletteAtlas);
                    else if (ctx.HasPendingSkinnedInstances)
                        Logger::Log::Error(
                            "[RenderGraph] AddPointShadowPassesForView(view {}, slot {}, face {}): "
                            "skinned instances pending but no SkinPaletteAtlas value is published — "
                            "declare ScheduleGpuSkinningAndRetarget(frame) BEFORE the point shadow "
                            "passes",
                            ctx.View, slot, face);
                    if (ctx.DrawStreamOrdering.IsValid())
                        p.Read(ctx.DrawStreamOrdering, RenderGraph::RGBufferRead::Indirect);
                    else if (ctx.HasPendingBucketerSlices)
                        Logger::Log::Error(
                            "[RenderGraph] AddPointShadowPassesForView(view {}, slot {}, face {}): "
                            "buckets are registered but no DrawStreamOrdering value is published — "
                            "declare ScheduleWorldBucketerDispatches(frame) BEFORE the point shadow "
                            "passes",
                            ctx.View, slot, face);

                    RenderGraph::RGAttachmentOps dops{};
                    dops.Load = RenderGraph::RGLoadOp::Clear;
                    dops.Store = RenderGraph::RGStoreOp::Store;
                    dops.Clear.Depth = Rendering::ReverseZ::kClearFar;
                    p.AttachDepth(atlas, dops, RenderGraph::RGDepthAccess::ReadWrite,
                                  RenderGraph::RGRange{.BaseLayer = globalSlice, .LayerCount = 1});
                },
                [rsPtr, params = std::move(params)](RenderGraph::RGContext& c) mutable
                { RecordDepthOnlyPass(c, std::move(params), rsPtr->MakeDepthDrawServices()); });
        }
    }
}

void ShadowMapRenderFeature::LogCascadeCacheStatsPeriodic(Rendering::ViewId viewId, bool enabled,
                                                          uint64_t casterContentVersion)
{
    constexpr uint32_t kLogPeriodFrames = 300;
    uint32_t& counter = m_CascadeCacheLogCounter[viewId];
    if (++counter % kLogPeriodFrames != 0)
        return;

    // Deltas since the previous window. Consuming advances the cache-side
    // snapshot in the same step, so no return below can leave the next window
    // double-counting this one.
    const CascadeShadowCache::StatsWindow windows = m_CascadeShadowCache.ConsumeStatsWindow(viewId);
    const CascadeShadowCache::Stats& window = windows.View;
    if (window.Evaluated == 0)
        return;

    const uint64_t evalW = window.Evaluated;
    const uint64_t skipW = window.Skipped;
    const uint64_t cachedW = window.CauseCounts[static_cast<size_t>(CascadeCacheDirtyCause::Cached)];

    // Each cascade keeps its own layer, so the storm rule reads each cascade's window. It warns on the first window
    // of a cascade's episode only, then drops to Info.
    bool warnedStorm = false;
    for (uint32_t cascade = 0; cascade < CascadeShadowCache::kMaxCascadesPerView; ++cascade)
    {
        const CascadeShadowCache::Stats& cascadeWindow = windows.Cascades[cascade];
        const bool stormWindow = IsCascadeCacheStormWindow(cascadeWindow, enabled, kLogPeriodFrames);
        const bool wasStormActive = m_CascadeShadowCache.ExchangeStormActive(viewId, cascade, stormWindow);
        if (!stormWindow || wasStormActive)
            continue;
        Logger::Log::Warning(
            "[CascadeCache] view {} cascade {} enabled but ZERO hits (skips or kept-layer restores) over {} "
            "evaluations — invalidation storm ({})",
            static_cast<uint32_t>(viewId), cascade, cascadeWindow.Evaluated,
            FormatCascadeCacheCauseHistogramForCascade(windows, cascade, casterContentVersion));
        warnedStorm = true;
    }
    if (warnedStorm)
        return;

    // A window whose every evaluation was a cache hit reprints identical numbers
    // for as long as the scene sits still. The storm edge above is computed first
    // and unconditionally, so staying quiet here cannot swallow it.
    if (skipW == evalW)
        return;

    // Twin of the [IdleElision] cause windows and behind the same opt-in: same
    // periodic shape, same investigation-only audience. The window snapshot is
    // consumed unconditionally at the top, so gating only the emission here
    // leaves no baseline behind.
    if (!Rendering::IdleElisionLoggingEnabled())
        return;

    const CascadeMotionScheduler::Stats& motion =
        m_MotionScheduler.GetStats(static_cast<uint32_t>(viewId));
    const std::string causes = FormatCascadeCacheCauseHistogram(windows, casterContentVersion);
    Logger::Log::Info("[CascadeCache] view {} {} window: eval {} skip {} cached {} | miss causes: "
                      "{} | motion-cap {}: deferred {} forcedAge {} forcedBeyondCap {}",
                      static_cast<uint32_t>(viewId), enabled ? "ON" : "off(measuring)", evalW,
                      skipW, cachedW, causes, m_MotionCap, motion.Deferred, motion.ForcedByAge,
                      motion.ForcedBeyondCap);
}

} // namespace Engine::Renderer
} // namespace GameEngine
