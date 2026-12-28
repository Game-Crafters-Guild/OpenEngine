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
#include "Engine/Rendering/CascadeCasterOutline.h"
#include "Engine/Rendering/DepthDrawPlanCache.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/MaterialDeformationMargins.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/WorldDrawBuilder.h"
#include "Logger/Logger.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RecomputeElision.h"
#include "Rendering/Core/RenderGraph/RGRealize.h"
#include "Rendering/Core/ReverseZ.h"
#include "Types/Fnv1a.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "RenderServicesDetail.h"

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace ::GameEngine::Rendering;

namespace
{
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

// The view-space split distance at the near end of cascade `c`'s slice: 0 for cascade 0.
float SliceNearSplit(const CascadeFrameData& frame, uint32_t c)
{
    return c == 0 ? 0.0f : frame.SplitDistances[c - 1];
}

// The pass suffixes of the sun's cascades and of their glass tint, by cascade. The node keeps one pass name for each.
constexpr std::array<const char*, kMaxShadowCascades> kCascadePassSuffixes = {"Cascade0", "Cascade1", "Cascade2",
                                                                              "Cascade3"};
constexpr std::array<const char*, kMaxShadowCascades> kGlassTintPassSuffixes = {"GlassTint0", "GlassTint1",
                                                                                "GlassTint2", "GlassTint3"};
static_assert(kMaxShadowCascades == 4, "give each cascade a pass suffix in both tables");

// True when entry c of `suffixes` is `stem` followed by the digit c.
constexpr bool CountsFromZero(const std::array<const char*, kMaxShadowCascades>& suffixes, std::string_view stem)
{
    for (uint32_t c = 0; c < suffixes.size(); ++c)
    {
        const std::string_view suffix(suffixes[c]);
        if (suffix.size() != stem.size() + 1 || !suffix.starts_with(stem) || suffix.back() != static_cast<char>('0' + c))
            return false;
    }
    return true;
}
static_assert(CountsFromZero(kCascadePassSuffixes, "Cascade") && CountsFromZero(kGlassTintPassSuffixes, "GlassTint"),
              "entry c of each suffix table names cascade c");

// Holds the longest per-view shadow name, "PointShadow[View#<10-digit id>.Slot<15>.Face<5>]" (41 bytes), and its null byte.
constexpr std::size_t kShadowViewNameCapacity = 48;

// The node's kept pass name for `suffix`, or the suffix itself in a context with no view declaration.
const char* KeptPassName(const FeatureDeclareContext& ctx, const char* suffix)
{
    return ctx.HasPassNames() ? ctx.PassName(suffix).c_str() : suffix;
}

// A tint draw addresses a whole material and mesh group. Prove coverage across
// ALL meshes of each material so a far row, another parity, or an instance
// without its own submission cannot hide behind a submitted representative.
uint32_t ComputeEmptyTintMask(RenderServices& rs, const Rendering::RenderGraph::RGFrame& frame,
                              Rendering::ViewId viewId, uint32_t count)
{
    const auto* scene = rs.GetGPUScene();
    const auto* culling = rs.GetGPUCullingPipeline();
    const auto* streams = rs.GetDrawStreamBuilder();
    if (!scene || !culling || !streams || rs.GetProfile().IsCompat())
        return 0;

    const auto& draws = rs.GetWorldDrawBuilder();
    const auto slots = draws.GetTintCandidates(viewId);
    const auto keys = draws.GetBatchKeys(viewId, WorldDrawBuilder::KeySpan::TintCaster);
    if (slots.empty() || keys.empty() || keys.size() > WorldDrawBuilder::kMaxTintCandidates)
        return 0;

    const auto* group = culling->PublishedShadowCascades(frame, viewId, *scene);
    if (!group || group->cascadeCount != count)
        return 0;
    std::array<uint32_t, Rendering::kMaxCullingViewsPerDispatch> offsets{};
    uint32_t mask = 0;
    for (const auto& range : culling->GetViewVisibilityRanges())
    {
        if (range.viewId != viewId || range.slicePhase != 0 || range.cascadeIndex >= count)
            continue;
        const uint32_t bit = 1u << range.cascadeIndex;
        if ((mask & bit) != 0 || range.visibilityCount != group->instanceCount)
            return 0;
        mask |= bit;
        offsets[range.cascadeIndex] = range.visibilityOffset;
    }
    if (mask != (1u << count) - 1u ||
        !streams->HasCulledShadowSlices(frame, viewId, std::span(offsets).first(count), scene->GetBatchRegistry()))
        return 0;

    // Keys are sorted by color class. Only an unmerged material-dependent
    // class addresses this exact material in both the recorder and the table.
    uint32_t expected = 0;
    uint32_t lastMaterial = ~0u;
    for (const auto& key : keys)
    {
        if (key.colorClassId != key.materialIndex || key.meshIndex >= scene->GetMeshes().size())
            return 0;
        if (key.materialIndex == lastMaterial)
            continue;
        lastMaterial = key.materialIndex;
        const uint32_t capacity = streams->ShadowMaterialCapacity(lastMaterial);
        if (capacity == 0 || capacity > slots.size() - expected ||
            rs.Materials().GetMaterialDepthClass(lastMaterial) != Rendering::MaterialDepthClass::MaterialDependent)
            return 0;
        expected += capacity;
    }

    const auto margins = culling->GetMaterialDeformationMargins();
    const auto& rows = scene->GetInstances();
    uint32_t covered = 0;
    uint32_t previous = ~0u;
    for (uint32_t slot : slots)
    {
        if (slot >= rows.size())
            return 0;
        if (slot == previous)
            continue;
        previous = slot;
        const auto& row = rows[slot];
        if (row.meshIndex >= scene->GetMeshes().size() ||
            (row.flags & Rendering::kInstanceFlagDepthMaterialDependent) == 0 ||
            !std::ranges::binary_search(keys, row.materialIndex, {}, &WorldDrawBuilder::BatchKey::materialIndex))
            return 0;
        ++covered;
        const auto center = Rendering::SectorLocalPointRelativeTo(
            row.boundingCenter, row.sectorPacked[0], row.sectorPacked[1], group->originSector);
        const float radius = DeformedCullRadius(row, margins) * Rendering::kCullMarginConservative;
        if (!std::isfinite(radius) || row.boundingRadius < 0.0f ||
            !std::isfinite(center.x) || !std::isfinite(center.y) || !std::isfinite(center.z))
            return 0;
        for (uint32_t c = 0; c < count; ++c)
            if ((mask & (1u << c)) != 0 && !OutsideCascadeCasterSides(center, radius, group->frustumPlanes[c]))
                mask &= ~(1u << c);
        if (!mask)
            return 0;
    }
    return covered == expected ? mask : 0;
}

// Records that the pass named by `suffix` is not declared this frame. The name is looked up only while the frame
// records profiling rows.
void NoteSkippedPass(Rendering::RenderGraph::RGFrame& frame, const FeatureDeclareContext& ctx, const char* suffix,
                     Rendering::RenderGraph::RGFrame::RGSkippedPassState state)
{
    if (frame.ProfilingEnabled())
        frame.NoteSkippedPass(KeptPassName(ctx, suffix), state);
}
} // namespace

// GE_SHADOW_STATIC_CACHE is read once and stays ON unless explicitly set to "0".
bool ShadowMapRenderFeature::IsStaticShadowCacheEnabled()
{
    static const bool s_Enabled = []()
    {
        const char* env = std::getenv("GE_SHADOW_STATIC_CACHE");
        return !env || std::strcmp(env, "0") != 0;
    }();
    return s_Enabled;
}

// Each field changes the rasterized layer. Under the fit freeze the camera, the caster footprint and the reader outline
// are the cascade's snapshot of its last refit; with the freeze off, the view's camera and this frame's footprint and
// outline. Contributor depth
// commands (terrain, ocean) have no epoch, so a slot that has them renders every frame.
CascadeRenderInputs ShadowMapRenderFeature::BuildCascadeCacheInputs(RenderServices& rs, ViewId viewId,
                                                                    const CascadeFrameData& fd, uint32_t cascadeIndex,
                                                                    uint64_t physicalId, uint32_t resolution,
                                                                    bool hasContributorCommands, bool fitFreeze,
                                                                    bool outlineCulls, CascadeShadowCache& cache,
                                                                    uint32_t cacheSlot)
{
    CascadeRenderInputs in{};
    in.LightVP = fd.LightVP[cascadeIndex];
    in.LightVPRel = fd.LightVPRel[cascadeIndex];
    if (fitFreeze)
        in.CameraViewProj = fd.CullCameraViewProj[cascadeIndex];
    if (fd.CasterFootprintApplies[cascadeIndex])
        in.CasterFootprint = fd.CasterFootprint[cascadeIndex];
    in.CasterOutline = fd.CasterOutline[cascadeIndex];
    ComposeScheduledCasterCullPlanes(fd, cascadeIndex, outlineCulls, fitFreeze, in.CasterCullPlanes.data());
    in.RenderOriginSector = fd.RenderOriginSector;
    in.Resolution = resolution;
    if (const auto* viewDesc = rs.Views().FindViewDesc(viewId))
    {
        in.WorldId = viewDesc->worldId;
        // Without a GPU scene no caster row can be read: each cascade takes every sway.
        CascadeDeformingCasters deforming{};
        if (const Rendering::GPUScene* scene = rs.GetGPUScene())
        {
            WorldDrawBuilder& builder = rs.GetWorldDrawBuilder();
            deforming.Known = true;
            deforming.Instances = builder.GetDeformingCasterInstances(viewId);
            deforming.Rows = scene->GetInstances();
            deforming.DeformationMargins = rs.Materials().MaterialDeformationMarginSpanAsLastCulled();
            deforming.SetHash = builder.GetDeformingCasterSetHash(viewId);
            deforming.MarginRevision = rs.Materials().MaterialDeformationMarginRevision();
        }
        const CascadeShadowCache::CasterEpochs epochs =
            cache.TrackCasterChanges(viewId, cacheSlot, in, rs.ReadShadowCasterChanges(in.WorldId), deforming);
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
        // The node clamps its cascade count to kMaxShadowCascades; the clamp here keeps every context inside the
        // suffix tables.
        const uint32_t cascadeCount = std::min(ctx.CascadeCount, kMaxShadowCascades);
        uint32_t updatedMask = 0u;
        for (uint32_t c = 0; c < cascadeCount; ++c)
            if (DeclareCascadePass(frame, rs, ctx, c, kCascadePassSuffixes[c]).IsValid())
                updatedMask |= 1u << c;
        const Mathematics::Vector3 lightDirWS(ctx.DirectionalLightDirWS[0], ctx.DirectionalLightDirWS[1],
                                              ctx.DirectionalLightDirWS[2]);
        for (uint32_t c = 0; c < cascadeCount; ++c)
            DeclareTransmittancePass(frame, rs, ctx, c, lightDirWS, kGlassTintPassSuffixes[c]);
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
        const bool buildPyramid = ctx.ViewNeedsCascades && BuildsPcssPyramid(rs, ctx.View);
        RenderGraph::RGTexture pyramidSrc{};
        uint32_t pyramidCascades = 0;
        float pyramidKernelTexels = 0.0f;
        if (buildPyramid)
        {
            // The import also ADOPTS, so it stays inside this gate: never a side
            // effect of an off pyramid.
            pyramidSrc = rs.ImportShadowMapArrayRG(frame, ctx.View, ctx.Seam);
            // The RENDERED cascade count bounds the pyramid's reduction, not the
            // pipeline's configured maximum. A light asking for fewer cascades leaves the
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
        if (!IsStaticShadowCacheEnabled())
            updatedMask = ~0u;
        rs.PublishPcssPyramid(ctx.Seam, frame, ctx.View,
                              m_MinMaxPyramid.Declare(frame, rs, ctx.View, pyramidSrc,
                                                      GetConfig().Resolution, pyramidCascades,
                                                      pyramidKernelTexels, buildPyramid,
                                                      {updatedMask}));
    }

    // Punctual families are independent of the directional light: always
    // attempted, each no-ops unless its ctx snapshot is present. Declared in the
    // fixed area->spot->point order the node's no-light branch and the S1 full
    // branch's rs->Add* calls both produced — so recording order is unchanged.
    DeclareAreaPass(frame, rs, ctx);
    DeclareSpotPass(frame, rs, ctx);
    DeclarePointPasses(frame, rs, ctx);
}

bool ShadowMapRenderFeature::BuildsPcssPyramid(RenderServices& rs, Rendering::ViewId viewId) const
{
    return IsInitialized() && rs.Textures().IsBindlessEnabled() &&
           ResolveEffectiveFilterQuality(rs, viewId) == ShadowFilterQuality::PCSS;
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
    const bool tintWriter = tintDeclares && rs.HasDepthCommands(viewId, DepthPassType::TransmittanceCascade);
    const bool tintContrib = cascadeContrib || tintWriter;
    if (tintDeclares && !tintWriter && ctx.DrawStreamOrdering.IsValid() && !ctx.WorldAlreadyDeclared &&
        GetMotionFramePlan(viewId, plan.FrameStamp).FrameStamp != plan.FrameStamp)
        plan.EmptyTintMask = ComputeEmptyTintMask(rs, frame, viewId, numCascades);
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
    CascadeMotionScheduler::LightTurn turn{};
    const Rendering::CameraData& camera = rs.Views().ResolveCameraData(viewId);
    const Mathematics::Matrix4x4 cameraViewProjRel = camera.viewProjRel;
    const CameraReaderFrustum readers =
        MakeCameraReaderFrustum(camera, Mathematics::Inverse(camera.viewProjRel), FindEyeReaderSquare(viewId));
    // CasterDeformation only when no Motion pair carries a camera or fit cause.
    CascadeMotionSource source = CascadeMotionSource::CasterDeformation;
    std::array<CascadeRenderInputs, kMaxShadowCascades> depthInputs{};
    uint32_t dirtyMask = 0;
    for (uint32_t c = 0; c < numCascades; ++c)
    {
        const CascadeRenderInputs depthIn = BuildCascadeCacheInputs(
            rs, viewId, *frameData, c, depthPhys, res, cascadeContrib, m_FitFreezeEnabled, CasterOutlineCulls(),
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
                rs, viewId, *frameData, c, tintPhys, res, tintContrib, m_FitFreezeEnabled, CasterOutlineCulls(),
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
        depthInputs[c] = depthIn;
        dirtyMask |= depthCause != CascadeCacheDirtyCause::Cached ? 1u << c : 0u;
        const CascadeCacheDirtyCause* pairTintCause = tintDeclares ? &tintCause : nullptr;
        classes[c] = ClassifyCascadePair(depthCause, pairTintCause, lockstep);
        if (IsCameraMotionPair(classes[c], depthCause, pairTintCause))
            source = CascadeMotionSource::Camera;
        if (fits && (*fits)[c].Valid)
        {
            staleness[c] = frame.FrameIndex() - (*fits)[c].FrameStamp;
            turn.NeedTexels[c] = LightTurnNeedTexels((*fits)[c], *frameData, c, res);
            if (ContentHoldsUnderLightTurn((*fits)[c], *frameData, c, cameraViewProjRel))
                turn.CameraStillMask |= 1u << c;
        }
    }

    plan.DeferMask = m_MotionScheduler
                         .PlanFrame(static_cast<uint32_t>(viewId), numCascades, classes, staleness, turn,
                                    cap, m_MotionMaxAge, source)
                         .DeferMask;
    // A planned deferral whose retained casters miss a place that this frame's readers sample is cancelled: the pair
    // draws now, and no reader samples a layer culled for an older camera. The other pairs keep their plan.
    for (uint32_t c = 0; c < numCascades; ++c)
    {
        if ((plan.DeferMask >> c & 1u) != 0u && fits &&
            !RetainedLayersServeReaders((*fits)[c], tintDeclares && tintFits ? &(*tintFits)[c] : nullptr, *frameData,
                                        c, readers))
        {
            plan.DeferMask &= ~(1u << c);
            m_MotionScheduler.CancelDeferral(static_cast<uint32_t>(viewId));
        }
    }
    m_MotionPlanByView[viewId] = plan;
    // The declares run nearest first, so the cascades that draw compete here for the view's static capture.
    m_CascadeShadowCache.ReserveStaticCapture(viewId, plan.FrameStamp, std::span(depthInputs).first(numCascades),
                                              dirtyMask & ~plan.DeferMask);

    // Both depth and tint keep the retained layer. The world scatter was scheduled earlier
    // and can now omit these slices without changing the other views' range offsets.
    if (plan.DeferMask != 0)
    {
        if (auto* streams = rs.GetDrawStreamBuilder())
            streams->LimitCascadeScatters(frame, static_cast<uint32_t>(viewId), plan.DeferMask,
                                          GPUDrawStreamBuilder::CascadeScatter::Deferred);
    }
}

ShadowMapRenderFeature::MotionFramePlan ShadowMapRenderFeature::GetMotionFramePlan(
    Rendering::ViewId viewId, uint64_t frameStamp) const
{
    const auto it = m_MotionPlanByView.find(viewId);
    return it != m_MotionPlanByView.end() && it->second.FrameStamp == frameStamp ? it->second : MotionFramePlan{};
}

void ShadowMapRenderFeature::CommitTintLayer(Rendering::ViewId viewId, uint32_t cascadeIndex, uint64_t frameStamp,
                                              const CascadeRenderInputs& inputs, CascadeShadowCache::LayerUpdate update)
{
    m_CascadeShadowCache.OnRendered(viewId, CascadeShadowCache::kTintSlotBase + cascadeIndex, inputs, update,
                                    CullUsedDeclaredFit(viewId));
    CascadeContentFit& fit = m_TintContentFit[viewId][cascadeIndex];
    fit.LightVP = inputs.LightVP;
    fit.CasterOutline = inputs.CasterOutline;
    fit.FrameStamp = frameStamp;
    fit.Valid = true;
}

ShadowMapRenderFeature::StaticCasterLayerRG ShadowMapRenderFeature::ImportStaticCasterLayerRG(
    Rendering::RenderGraph::RGFrame& frame, ViewId viewId)
{
    ImportedStaticCasterLayer& imported = m_StaticCasterLayerByView.GetOrInsert(viewId);
    if (imported.ImportedFor.IsFor(frame))
        return imported.Layer;

    // One depth layer per layer of the cascade array, as SunShadowMapBytesPerView counts it. The layer copies need
    // the transfer usage.
    Rendering::TextureDesc desc = CascadeLayersDesc(m_Config.NumCascades);
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::DepthStencil | Rendering::TextureUsage::TransferSrc |
                                       Rendering::TextureUsage::TransferDst);
    if (imported.PoolName.empty())
        imported.PoolName = "ShadowStaticLayers.View" + std::to_string(static_cast<uint32_t>(viewId));
    desc.debugName = imported.PoolName.c_str();
    imported.Layer = {};
    imported.Layer.Texture = frame.ImportPersistentTexture(imported.PoolName.c_str(), desc, &imported.Layer.Fresh);
    // A copy that the device refused holds no physical: the view keeps no copy and draws all its casters.
    if (imported.Layer.Texture.IsValid() && !frame.PhysicalTexture(imported.Layer.Texture).IsValid())
    {
        ReportSunShadowTextureNotAllocated(viewId, SunShadowTexture::StillCasterCopy, m_Config.Resolution,
                                           Rendering::RenderGraph::EstimateBytes(desc));
        imported.Layer = {};
    }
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
    uint32_t cascadeIndex, const char* passSuffix)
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
            "declared — a later cascade derives WAR (the world samples frame N-1 shadows); "
            "declare producers BEFORE the world pass",
            viewId, cascadeIndex);

    // Import (and adopt) before the cache reads below: on a pooled-physical change
    // the adopt drops the retained-layer records and content fits. It keeps the
    // frame data, so the cascade renders into the new physical on that frame.
    const RenderGraph::RGTexture shadowArr = rs.ImportShadowMapArrayRG(frame, viewId, ctx.Seam);
    if (!shadowArr.IsValid())
    {
        NoteSkippedPass(frame, ctx, passSuffix, RenderGraph::RGFrame::RGSkippedPassState::MissingInput);
        return {};
    }

    const CascadeFrameData* frameData = GetCachedFrameData(viewId);
    if (!frameData || cascadeIndex >= frameData->NumCascades)
    {
        NoteSkippedPass(frame, ctx, passSuffix, RenderGraph::RGFrame::RGSkippedPassState::MissingInput);
        return {};
    }

    const uint32_t res = GetConfig().Resolution;
    const Rendering::ViewDesc* viewDesc = rs.Views().FindViewDesc(viewId);
    // A cascade whose static records do not pay for the copy imports no layer. When no cascade of the view imports
    // the view's array, the pool frees it after its age. A later turn-on allocates the array again: one array per
    // view, only after it was idle for the pool's limit.
    const uint32_t cacheSlot = CascadeShadowCache::kDepthSlotBase + cascadeIndex;
    const bool layerEligible = viewDesc && KeepsStaticCasterLayer(*viewDesc, cascadeIndex);
    const StaticCasterLayerRG staticLayer =
        layerEligible && m_CascadeShadowCache.KeepsStaticLayer(viewId, cacheSlot)
            ? ImportStaticCasterLayerRG(frame, viewId)
            : StaticCasterLayerRG{};

    // Static-scene cascade cache (GE_SHADOW_STATIC_CACHE, default ON; =0
    // forces the always-render baseline): when
    // every content input matches the last settled render, skip the whole pass
    // — the pooled persistent layer already holds exactly what a re-render
    // would produce, and the world pass keeps sampling it through the import
    // above (the point-shadow L1a contract, cascade edition). Evaluated even
    // when disabled so the periodic stats measure the achievable hit rate; a
    // miss falls through to the normal declare and commits via OnRendered.
    CascadeRenderInputs cacheIn = BuildCascadeCacheInputs(
        rs, viewId, *frameData, cascadeIndex,
        static_cast<uint64_t>(frame.PhysicalTexture(shadowArr)), res,
        rs.HasDepthCommands(viewId, DepthPassType::ShadowCascade), m_FitFreezeEnabled, CasterOutlineCulls(),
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
    const CascadeShadowCache::Decision decision = m_CascadeShadowCache.Evaluate(
        viewId, cacheSlot, frame.FrameIndex(), cacheIn, IsStaticShadowCacheEnabled(),
        /*includeCameraInSettle=*/m_FitFreezeEnabled);
    if (decision.Skip)
    {
        CountCascadeOutcome(rs, viewId, cascadeIndex, CascadeFrameOutcome::Cached, decision.Cause);
        // Cached skip: the retained content is byte-identical to the current
        // fit, so refresh its stamp — the motion scheduler's staleness input
        // measures drift, and provably-current content has none.
        if (const auto it = m_CascadeContentFit.find(viewId);
            it != m_CascadeContentFit.end() && it->second[cascadeIndex].Valid)
            it->second[cascadeIndex].FrameStamp = frame.FrameIndex();
        NoteSkippedPass(frame, ctx, passSuffix, RenderGraph::RGFrame::RGSkippedPassState::Cached);
        return {};
    }
    // OnScheduleCulling skipped GPU culling and draw-stream scatter for this cascade;
    // mark MissedDraws to force a full re-cull next frame and never commit a blank layer.
    const bool cullSkippedMidFrameMiss = IsCascadeCullSkipped(viewId, cascadeIndex);
    if (cullSkippedMidFrameMiss)
    {
        rs.DepthUnderDraw().Mark(static_cast<uint32_t>(viewId),
                                 static_cast<uint8_t>(DepthPassType::ShadowCascade), cascadeIndex,
                                 DepthUnderDrawKind::MissedDraws);
        Logger::Log::Warning(
            "[ShadowMap] View {} cascade {} missed static cache after cull skip (cause {}); "
            "scheduling full re-cull next frame",
            viewId, cascadeIndex, CascadeCacheDirtyCauseName(decision.Cause));
        const bool retainedLayerValid = decision.Cause != CascadeCacheDirtyCause::FirstRender &&
                                        decision.Cause != CascadeCacheDirtyCause::PhysicalChanged;
        if (retainedLayerValid)
        {
            CountCascadeOutcome(rs, viewId, cascadeIndex, CascadeFrameOutcome::Held, decision.Cause);
            NoteSkippedPass(frame, ctx, passSuffix, RenderGraph::RGFrame::RGSkippedPassState::MissingInput);
            return {};
        }
    }
    // Motion round-robin deferral (GE_SHADOW_MOTION_CAP): the frame plan chose
    // to keep this cascade's retained layer for one more frame. No pass, no
    // OnRendered — the cache record and content fit keep describing the
    // retained content, and BuildShadowDataGPU samples it through that fit.
    const auto plan = GetMotionFramePlan(viewId, frame.FrameIndex());
    if ((plan.DeferMask & (1u << cascadeIndex)) != 0)
    {
        CountCascadeOutcome(rs, viewId, cascadeIndex, CascadeFrameOutcome::Deferred, decision.Cause);
        NoteSkippedPass(frame, ctx, passSuffix, RenderGraph::RGFrame::RGSkippedPassState::Deferred);
        return {};
    }
    CountCascadeOutcome(rs, viewId, cascadeIndex, CascadeFrameOutcome::Drawn, decision.Cause);
    const char* passName = KeptPassName(ctx, passSuffix);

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
    // A cascade that keeps no layer still runs the keep rule, which turns the layer on again.
    GPUDrawStreamBuilder* streams = rs.GetDrawStreamBuilder();
    if (!cullSkippedMidFrameMiss && (staticLayer.Texture.IsValid() || layerEligible))
    {
        // The test seam's one branch: log the cascade's newest check, and keep this frame's params for a reference
        // pass.
        if (m_VerifyStaticCasterLayers && staticLayer.Texture.IsValid())
        {
            ResolveStaticLayerVerify(viewId, cascadeIndex);
            referenceParams = params;
        }
        // A fresh physical holds no earlier capture. The static content still holds, so the slot can capture at once.
        if (staticLayer.Fresh)
            m_CascadeShadowCache.DropStaticLayer(viewId, cacheSlot, CascadeCacheDirtyCause::PhysicalChanged);
        // A capture freezes this frame's draw list, so the declaration must have reused the cull's fit.
        const auto fit = m_ViewFits.find(viewId);
        const bool refitAfterCull = fit != m_ViewFits.end() && fit->second.RefitAfterCull;
        StaticCasterCount count{};
        if (streams)
        {
            count.ScatterFrame = streams->FrameStamp();
            if (const std::optional<uint64_t> since = m_CascadeShadowCache.StaticCountRequest(viewId, cacheSlot))
                count.Records = streams->NewestShadowStaticCasters(static_cast<uint32_t>(viewId),
                                                                   static_cast<uint8_t>(cascadeIndex), *since);
        }
        staticMode = m_CascadeShadowCache.EvaluateStaticLayer(viewId, cacheSlot, frame.FrameIndex(), cacheIn,
                                                              IsStaticShadowCacheEnabled() && !refitAfterCull, count);
    }

    RenderGraph::RGPass pass;
    if (staticMode == StaticCasterLayerMode::Full)
    {
        // A slot that waits for a count keeps the class writes of the full pass's scatter.
        if (streams && !m_CascadeShadowCache.StaticCountRequest(viewId, cacheSlot))
            streams->LimitCascadeScatters(frame, static_cast<uint32_t>(viewId), 1u << cascadeIndex,
                                          GPUDrawStreamBuilder::CascadeScatter::HeadsOnly);
        pass = DeclareCascadeDepthPass(frame, rs, ctx, shadowArr, cascadeIndex, cascadeIndex, passName,
                                       RenderGraph::RGLoadOp::Clear, std::move(params), cacheIn,
                                       /*commitsRender=*/!cullSkippedMidFrameMiss);
    }
    else
    {
        using CasterClass = Rendering::GPUDrawStreamBuilder::CasterClass;
        // AddPass copies its name immediately. Reuse the prefix for the dynamic draw.
        constexpr char kDynamic[] = ".Dynamic";
        const char* copySuffix = staticMode == StaticCasterLayerMode::Capture ? ".StaticCapture" : ".StaticRestore";
        const size_t prefixSize = std::strlen(passName);
        const size_t copyBytes = std::strlen(copySuffix) + 1;
        const auto name = frame.AllocateArrayForOverwrite<char>(prefixSize + std::max(copyBytes, sizeof(kDynamic)));
        std::memcpy(name.data(), passName, prefixSize);
        std::memcpy(name.data() + prefixSize, copySuffix, copyBytes);
        if (staticMode == StaticCasterLayerMode::Capture)
        {
            DepthOnlyPassParamsRG staticParams = params;
            staticParams.DrawnCasterClass = CasterClass::Static;
            DeclareCascadeDepthPass(frame, rs, ctx, shadowArr, cascadeIndex, cascadeIndex, passName,
                                    RenderGraph::RGLoadOp::Clear, std::move(staticParams), cacheIn,
                                    /*commitsRender=*/false);
            // Each cascade copies to and from its own layer of the view's static layers.
            DeclareStaticLayerCopy(frame, name.data(), shadowArr, cascadeIndex,
                                   staticLayer.Texture, cascadeIndex, viewId, cacheSlot, cacheIn, /*captures=*/true);
            frame.MarkPersistentTextureInitialized(staticLayer.Texture);
        }
        else
        {
            DeclareStaticLayerCopy(frame, name.data(), staticLayer.Texture, cascadeIndex,
                                   shadowArr, cascadeIndex, viewId, cacheSlot, cacheIn, /*captures=*/false);
        }
        std::memcpy(name.data() + prefixSize, kDynamic, sizeof(kDynamic));
        params.DrawnCasterClass = CasterClass::Dynamic;
        pass = DeclareCascadeDepthPass(frame, rs, ctx, shadowArr, cascadeIndex, cascadeIndex,
                                       name.data(), RenderGraph::RGLoadOp::Load, std::move(params),
                                       cacheIn, /*commitsRender=*/true);
        if (referenceParams)
            DeclareStaticLayerVerify(frame, rs, ctx, shadowArr, cascadeIndex, passName, std::move(*referenceParams),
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
    cf.LightDirection = frameData->LightDirection;
    cf.CameraViewProj = rs.Views().ResolveCameraData(viewId).viewProjRel;
    cf.SliceNearSplit = SliceNearSplit(*frameData, cascadeIndex);
    cf.SliceFarSplit = frameData->SplitDistances[cascadeIndex];
    cf.CasterOutline = frameData->CasterOutline[cascadeIndex];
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
    params.PlanSlot = rs.DepthDrawPlans().AcquireSlot(params);
    const uint32_t drawCount = DepthPassDrawCount(params, rs.MakeDepthDrawServices());
    return frame.AddPass(
        passName, Rendering::PassPhase::kEarlySetup,
        [&ctx, target, targetLayer, cascadeIndex, load, drawCount](RenderGraph::RGPassBuilder& p)
        {
            // Each directional depth cascade renders into its own array layer with a
            // self-contained exec (own viewport/scissor + per-draw binds), so the
            // cascades record on workers at the same time.
            p.AllowRecordOnWorker(drawCount);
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
        [this, rsPtr, params = std::move(params), viewId, cacheSlot, cacheIn, commitsRender,
         cullUsedFit = CullUsedDeclaredFit(viewId)](RenderGraph::RGContext& c) mutable
        {
            RecordDepthOnlyPass(c, std::move(params), rsPtr->MakeDepthDrawServices());
            // Settle stamp only: this records that the layer was actually
            // rasterized. The fit receivers use is committed at declare.
            if (commitsRender)
                m_CascadeShadowCache.OnRendered(viewId, cacheSlot, cacheIn, CascadeShadowCache::LayerUpdate::Draw,
                                                cullUsedFit);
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
    uint32_t cascadeIndex, const Mathematics::Vector3& lightDirWS, const char* passSuffix)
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
        NoteSkippedPass(frame, ctx, passSuffix, RenderGraph::RGFrame::RGSkippedPassState::MissingInput);
        return {};
    }

    const CascadeFrameData* frameData = GetCachedFrameData(viewId);
    if (!frameData || cascadeIndex >= frameData->NumCascades)
    {
        NoteSkippedPass(frame, ctx, passSuffix, RenderGraph::RGFrame::RGSkippedPassState::MissingInput);
        return {};
    }

    const uint32_t res = GetConfig().Resolution;

    // Tint tests the opaque depth, so contributors to either family prevent an
    // ordinary cache hit. A proven empty tint is independent of opaque depth,
    // but a contributor writing tint still rules out retaining the clear.
    const uint32_t cacheSlot = CascadeShadowCache::kTintSlotBase + cascadeIndex;
    const CascadeRenderInputs cacheIn = BuildCascadeCacheInputs(
        rs, viewId, *frameData, cascadeIndex,
        static_cast<uint64_t>(frame.PhysicalTexture(tintArr)), res,
        rs.HasDepthCommands(viewId, DepthPassType::ShadowCascade) ||
            rs.HasDepthCommands(viewId, DepthPassType::TransmittanceCascade),
        m_FitFreezeEnabled, CasterOutlineCulls(), m_CascadeShadowCache, cacheSlot);
    m_CascadeShadowCache.MarkUnderDrew(
        viewId, cacheSlot,
        rs.DepthUnderDraw().Consume(static_cast<uint32_t>(viewId),
                                    static_cast<uint8_t>(DepthPassType::TransmittanceCascade),
                                    cascadeIndex));
    const auto decision = m_CascadeShadowCache.Evaluate(viewId, cacheSlot, frame.FrameIndex(), cacheIn,
                                                        IsStaticShadowCacheEnabled(), m_FitFreezeEnabled);
    if (decision.Skip)
    {
        // Cached skip: the retained tint content is byte-identical to the
        // current fit — refresh its stamp so the pair-lockstep gate keeps
        // seeing matching content fits (mirrors the depth family).
        if (const auto it = m_TintContentFit.find(viewId);
            it != m_TintContentFit.end() && it->second[cascadeIndex].Valid)
            it->second[cascadeIndex].FrameStamp = frame.FrameIndex();
        NoteSkippedPass(frame, ctx, passSuffix, RenderGraph::RGFrame::RGSkippedPassState::Cached);
        return {};
    }
    // Motion round-robin deferral: the tint twin follows its depth cascade's
    // defer decision (same DeferMask bit) — both sample through the ONE
    // ge_shadowVP, so the pair's retained content must stay in lockstep. The
    // plan phase already canceled the deferral if EITHER family carried a
    // correctness-class cause or the families' content fits desynced
    // (transmission-visibility gap).
    const auto plan = GetMotionFramePlan(viewId, frame.FrameIndex());
    if ((plan.DeferMask & (1u << cascadeIndex)) != 0)
    {
        NoteSkippedPass(frame, ctx, passSuffix, RenderGraph::RGFrame::RGSkippedPassState::Deferred);
        return {};
    }

    // A clear has no fit dependence. After the paired motion decision, a known
    // neutral physical layer is already the exact output of another empty pass.
    const bool empty = (plan.EmptyTintMask & (1u << cascadeIndex)) != 0;
    if (empty && decision.HasNeutralTint)
    {
        CommitTintLayer(viewId, cascadeIndex, frame.FrameIndex(), cacheIn,
                        CascadeShadowCache::LayerUpdate::RetainClearTint);
        NoteSkippedPass(frame, ctx, passSuffix, RenderGraph::RGFrame::RGSkippedPassState::Cached);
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
        KeptPassName(ctx, passSuffix), Rendering::PassPhase::kEarlySetup,
        [&ctx, shadowArr, tintArr, cascadeIndex](RenderGraph::RGPassBuilder& p)
        {
            // Records inline, not on a worker: the exec writes m_TintContentFit, a map
            // without a lock, and two tint cascades would write it at the same time.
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
        [this, rsPtr, params = std::move(params), viewId, cacheIn, cascadeIndex, empty,
         frameStamp = frame.FrameIndex()](RenderGraph::RGContext& c) mutable
        {
            if (!empty)
                RecordDepthOnlyPass(c, std::move(params), rsPtr->MakeDepthDrawServices());
            CommitTintLayer(viewId, cascadeIndex, frameStamp, cacheIn,
                            empty ? CascadeShadowCache::LayerUpdate::ClearTint : CascadeShadowCache::LayerUpdate::Draw);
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
            "later area pass derives WAR (the world samples frame N-1 shadows); declare "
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
    const auto mapName = FormatFixedName<kShadowViewNameCapacity>("AreaShadowMap.View", static_cast<uint32_t>(viewId));
    td.debugName = mapName.data();
    const RenderGraph::RGTexture areaMap = frame.ImportPersistentTexture(mapName.data(), td);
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
    params.PlanSlot = rs.DepthDrawPlans().AcquireSlot(params);

    const auto passName =
        FormatFixedName<kShadowViewNameCapacity>("AreaShadow[View#", static_cast<uint32_t>(viewId), "]");

    RenderServices* rsPtr = &rs;
    const uint32_t drawCount = DepthPassDrawCount(params, rs.MakeDepthDrawServices());
    return frame.AddPass(
        passName.data(), Rendering::PassPhase::kEarlySetup,
        [&ctx, areaMap, drawCount](RenderGraph::RGPassBuilder& p)
        {
            // Self-contained RecordDepthOnlyPass exec over a dedicated depth
            // target — worker-recordable like the cascades.
            p.AllowRecordOnWorker(drawCount);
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
            "later spot pass derives WAR (the world samples frame N-1 shadows); declare "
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
    const auto mapName = FormatFixedName<kShadowViewNameCapacity>("SpotShadowMap.View", static_cast<uint32_t>(viewId));
    td.debugName = mapName.data();
    const RenderGraph::RGTexture spotMap = frame.ImportPersistentTexture(mapName.data(), td);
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
    params.PlanSlot = rs.DepthDrawPlans().AcquireSlot(params);

    const auto passName =
        FormatFixedName<kShadowViewNameCapacity>("SpotShadow[View#", static_cast<uint32_t>(viewId), "]");

    RenderServices* rsPtr = &rs;
    const uint32_t drawCount = DepthPassDrawCount(params, rs.MakeDepthDrawServices());
    return frame.AddPass(
        passName.data(), Rendering::PassPhase::kEarlySetup,
        [&ctx, spotMap, drawCount](RenderGraph::RGPassBuilder& p)
        {
            // Self-contained RecordDepthOnlyPass exec over a dedicated depth
            // target — worker-recordable like the cascades.
            p.AllowRecordOnWorker(drawCount);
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
            "later point passes derive WAR (the world samples frame N-1 shadows); declare "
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
    const auto mapName =
        FormatFixedName<kShadowViewNameCapacity>("PointShadowAtlas.View", static_cast<uint32_t>(viewId));
    td.debugName = mapName.data();
    const RenderGraph::RGTexture atlas = frame.ImportPersistentTexture(mapName.data(), td);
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
            params.PlanSlot = rs.DepthDrawPlans().AcquireSlot(params);

            const auto passName = FormatFixedName<kShadowViewNameCapacity>(
                "PointShadow[View#", static_cast<uint32_t>(viewId), ".Slot", slot, ".Face", face, "]");

            RenderServices* rsPtr = &rs;
            const uint32_t drawCount = DepthPassDrawCount(params, rs.MakeDepthDrawServices());
            frame.AddPass(
                passName.data(), Rendering::PassPhase::kEarlySetup,
                [&ctx, atlas, slot, face, globalSlice, drawCount](RenderGraph::RGPassBuilder& p)
                {
                    // Each point face renders into its own atlas layer with a
                    // self-contained exec (tile-local viewport + per-draw binds).
                    p.AllowRecordOnWorker(drawCount);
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

float ShadowMapRenderFeature::LightTurnNeedTexels(const CascadeContentFit& content, const CascadeFrameData& frame,
                                                 uint32_t c, uint32_t resolution)
{
    const float texel = 2.0f * frame.OrthoHalfExtent[c] / static_cast<float>(resolution);
    // The same bits are no turn: a fused multiply-add leaves a residue in the cross product of a vector with itself.
    if (texel <= 0.0f ||
        std::memcmp(&content.LightDirection, &frame.LightDirection, sizeof(Mathematics::Vector3)) == 0)
        return 0.0f;
    // atan2 of the cross product keeps a step of a few thousandths of a degree that 1 - dot loses in fp32.
    const Mathematics::Vector3& a = content.LightDirection;
    const Mathematics::Vector3& b = frame.LightDirection;
    const float angle = std::atan2(Mathematics::Vector3::Cross(a, b).Length(), Mathematics::Vector3::Dot(a, b));
    return angle * frame.DepthSpan[c] / texel;
}

bool ShadowMapRenderFeature::ContentHoldsUnderLightTurn(const CascadeContentFit& content,
                                                        const CascadeFrameData& frame, uint32_t c,
                                                        const Mathematics::Matrix4x4& cameraViewProjRel)
{
    const float nearSplit = SliceNearSplit(frame, c);
    return content.Valid && content.Sector == frame.RenderOriginSector &&
           std::memcmp(&content.SliceNearSplit, &nearSplit, sizeof(float)) == 0 &&
           std::memcmp(&content.SliceFarSplit, &frame.SplitDistances[c], sizeof(float)) == 0 &&
           std::memcmp(&content.OrthoHalfExtent, &frame.OrthoHalfExtent[c], sizeof(float)) == 0 &&
           std::memcmp(content.CameraViewProj.Data(), cameraViewProjRel.Data(), sizeof(Mathematics::Matrix4x4)) == 0;
}

void ShadowMapRenderFeature::CountCascadeOutcome(RenderServices& rs, Rendering::ViewId viewId,
                                                 uint32_t cascadeIndex, CascadeFrameOutcome outcome,
                                                 CascadeCacheDirtyCause cause)
{
    const Rendering::GPUDrawStreamBuilder* streams = rs.GetDrawStreamBuilder();
    if (streams == nullptr || !streams->IsScatterStatsActive())
        return;
    m_CascadeShadowCache.CountOutcome(static_cast<uint32_t>(viewId), cascadeIndex, outcome, cause);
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
