#include "CBTTerrainECS/CBTRenderNode.h"

#include "CBTTerrainECS/CBTRenderFeature.h"

#include "CBTTerrain/CBTInstance.h"
#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/CBTResources.h"
#include "CBTTerrain/CBTUpdateNode.h"

#include "TerrainECS/TerrainRenderFeature.h"

#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/Pipeline/ForwardFogKeywords.h"
#include "Engine/Rendering/Pipeline/ReflectionsProvider.h"

#include "Rendering/Camera/CameraTypes.h" // ViewPurpose
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"

#include "Logger/Logger.h"

#include <cstdlib> // getenv (GE_CBT_DESC_DEBUG)

namespace GameEngine::CBTTerrainECS
{

using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

namespace
{
void EmitCbtForwardDraw(Pipeline::ViewDeclare& d, CBTRenderFeature& feature)
{
    auto& rs = d.Services;

    static const bool kCbtViewDebug = std::getenv("GE_CBT_DESC_DEBUG") != nullptr;
    if (kCbtViewDebug)
    {
        Logger::Log::Info("CBT.View id={} purpose={} rgFrame={} graph={} instance=0",
                          static_cast<uint32_t>(d.View.id), static_cast<int>(d.View.purpose),
                          d.Frame.FrameIndex(), static_cast<const void*>(&d.Frame));
    }

    const MaterialKeyword baseKeywords = rs.GetWorldPassKeywords(d.View.id).value_or(MaterialKeyword::None);
    // Key like WorldRenderNode: with SSSR the pass has a second color target, and a variant without the
    // keyword declares no output for it. Ask the providers, not the frame: CBT declares before WorldRenderNode,
    // so this frame's reflections and height fog are not yet recorded.
    const MaterialKeyword passKeywords = CBTRenderFeature::ComposeColorKeywords(
        baseKeywords,
        Engine::Renderer::Pipeline::ReflectionsProvider::WorldPassKeyword(d),
        Engine::Renderer::Pipeline::HeightFogPassKeyword(d));

    // The terrain's depth goes into the camera prepass (the draw's head), so GTAO, the screen-space shadows,
    // the light-cull depth bounds and every other reader of the prepass depth see the ground, and the world
    // pass can attach that depth read-only.
    feature.EmitForwardDraw(rs, d.Frame, d.View.id, passKeywords, /*withPrepassHead=*/true);
}

// The terrain's shadow on the directional light (TerrainShadowBake): declares this frame's bake
// when the sun or the heights changed and publishes the clearance map for this view. Planar
// terrains only; a spherical domain casts no map.
void DeclareTerrainShadow(Pipeline::ViewDeclare& d, CBTRenderFeature& feature,
                          const CBTTerrain::CBTFrameParams& params)
{
    if (feature.GetDomainConfig().DomainMode != CBTTerrain::kDomainPlanar)
        return;
    auto& rs = d.Services;
    TerrainShadowBakeInputs inputs = TerrainShadowBake::GeometryOf(params);
    inputs.Source = feature.GetTerrainShadowSource();
    // The height changes of the source the bake reads: a paged source also changes where a page is
    // assigned, released or fades, where the update re-evaluates the draw's corners too.
    const CBTTerrain::CBTClassifyDesc& classify = feature.GetClassify();
    CBTTerrain::HeightChangeCells changed = classify.TexelCells;
    if (inputs.Source.IsPaged())
        changed.Unite(classify.PageCells);
    inputs.DirtyMinU = changed.Bounds().X;
    inputs.DirtyMinV = changed.Bounds().Y;
    inputs.DirtyMaxU = changed.Bounds().Right();
    inputs.DirtyMaxV = changed.Bounds().Bottom();
    if (auto* terrainFeature = rs.GetFeature<TerrainECS::TerrainRenderFeature>())
        inputs.HeightUploadPass = terrainFeature->GetHeightmapUploadPassRG(d.Frame.FrameIndex(), &d.Frame);
    feature.GetTerrainShadowBake().DeclareForView(rs, d.Frame, d.View.id, d.View.worldId, inputs);
}
} // namespace

bool CBTRenderNode::Initialize(std::string /*nodeId*/, std::string /*nodeJson*/,
                               std::string* /*outError*/)
{
    return true;
}

void CBTRenderNode::RequestPipelinesAhead(const Pipeline::ViewPipelinesAhead& ahead)
{
    auto& rs = ahead.Services;
    if (!rs.GetDevice())
        return;
    if (!TerrainECS::TerrainRenderFeature::PurposeDrawsTerrain(ahead.View.purpose))
        return;
    auto* feature = rs.GetFeature<CBTRenderFeature>();
    if (!feature || !feature->IsActive())
        return;
    const auto* terrainRender = rs.GetFeature<TerrainECS::TerrainRenderFeature>();
    if (!terrainRender || !terrainRender->ViewDrawsActiveTerrain(ahead.View.UnpausedRenderLayerMask()))
        return;
    feature->RequestColorPipelines(rs, rs.Views().GetViewDeclaredWorldPassKeywords(ahead.View.id),
                                   ahead.WorldColorTargetsKey());
}

void CBTRenderNode::DeclareForView(Pipeline::ViewDeclare& d)
{
    auto& rs = d.Services;
    auto* device = rs.GetDevice();
    if (!device)
        return;

    // Every view that runs this node, drawn or paused, drops the views of a retired terrain texture before
    // any return below: the terrain feature frees the texture after its quarantine whether or not a view draws.
    // A no-op when nothing retired since the last call.
    auto& feature = rs.EnsureFeature<CBTRenderFeature>();
    if (auto* terrainFeature = rs.GetFeature<TerrainECS::TerrainRenderFeature>())
        feature.ConsumeTerrainRetire(*terrainFeature);
    if (d.View.worldPaused)
        return;

    // Game / EditorScene claim CBT.Update and draw. EditorPreview may draw only as
    // a follower of an update already recorded in THIS graph this frame (bookmark
    // preview shares the window graph with EditorScene). It must not ClaimUpdate or
    // BuildFrameParams: those would overwrite the scene camera's classify UBO, and
    // a solo EditorPreview graph (thumbnails / asset preview) is the device-lost
    // that closed this gate — draw without a producer, null set-2 vertex fetch.
    // UtilityCapture stays skipped; an ocean mirror draws the terrain through
    // CBTRenderFeature's forward emit, as a follower too. Every follower draws the claiming view's
    // tessellation through its own cull view's stream (CBTRenderFeature::BuildCullViewTable).
    if (!TerrainECS::TerrainRenderFeature::PurposeDrawsTerrain(d.View.purpose))
        return;

    // Quiescent by default: EnsureFeature only constructs the (empty) feature; the
    // ~14 MiB GPU bring-up in EnsureInitialized is deferred until a live Terrain
    // entity marks the feature active (CBTUpdateSystem, Extraction phase — runs
    // before this render-graph declaration), so an editor with no CBT terrain pays
    // nothing.
    if (!feature.IsActive())
        return;
    // A view whose layers miss the terrain's declares nothing of it: no update, draw or shadow.
    const auto* terrainRender = rs.GetFeature<TerrainECS::TerrainRenderFeature>();
    if (!terrainRender || !terrainRender->ViewDrawsActiveTerrain(d.View.ActiveRenderLayerMask()))
        return;
    if (!feature.EnsureInitialized(*device, rs))
        return;

    if (d.View.purpose == Rendering::ViewPurpose::EditorPreview)
    {
        if (!feature.UpdateDeclaredInGraph(&d.Frame, d.Frame.FrameIndex()))
            return;
        EmitCbtForwardDraw(d, feature);
        return;
    }

    // C7 planet observability (GE_CBT_PLANET_DEBUG): the falsifiable "planet is active"
    // signal for a runtime verify. The seed/re-seed already logs GE_CBT.Planet with the
    // domain + root count; this re-affirms it periodically (stall-free — no GPU readback
    // in the render path; live-bisector counts are covered by CBTTerrainTests). Idle
    // runs (env unset) pay nothing.
    static const bool kCBTPlanetDebug = std::getenv("GE_CBT_PLANET_DEBUG") != nullptr;
    if (kCBTPlanetDebug)
    {
        static uint32_t sPlanetLogThrottle = 0u;
        if ((sPlanetLogThrottle++ % 120u) == 0u)
        {
            const CBTTerrain::CBTInstance& inst = feature.GetInstance();
            Logger::Log::Info("GE_CBT.Planet domain={} roots={} baseDepth={} maxDepth={}",
                              inst.GetDomainMode() == CBTTerrain::kDomainSpherical ? "spherical"
                                                                                   : "planar",
                              inst.GetRootCount(), inst.GetBaseDepth(),
                              feature.GetClassify().TargetDepth);
        }
    }

    // The one place a device frame enters CBT: everything below (the height/atlas/coarse
    // ring binds, the params + surface + sculpt slot writes, and the push constant the GPU
    // reduces) derives its ring element from this counter, so CPU and GPU cannot disagree.
    // The device's own index is a CHANGE TOKEN, not a slot — reducing its wrapped value by
    // the ring depth strands element kCBTFrameParamsRing-1 forever, which is the whole
    // write-after-fence margin (see CBTFrameRingSlot). Per view, so idempotent within a frame.
    const uint32_t frameCounter = feature.GetInstance().AdvanceFrameCounter(device->GetFrameIndex());

    // Restart the tree from its roots when the domain changed, the drawn terrain was retired above or
    // replaced in the last BuildFrameParams, or the depth cap was lowered. Repeats within CBTTreeSeed's
    // window wait until they settle. Waits only its graphics submissions; no-op when nothing changed.
    feature.EnsureSeeded(frameCounter);

    // C4: gather this view's camera + the active terrain's heightmap/world-size (the
    // SAME data CDLOD renders) and bind the height source into this frame's ring slot.
    // Returns false when there is no active terrain -> nothing to render this frame.
    CBTTerrain::CBTFrameParams params{};
    if (!feature.BuildFrameParams(rs, d.View.id, d.RenderWidth, d.RenderHeight, frameCounter, params))
        return;
    // A tree restarted above draws its settled shape at this camera from this frame on.
    feature.RefineRestartedTree(params, frameCounter);

    const void* graph = &d.Frame;
    const uint64_t rgFrame = d.Frame.FrameIndex(); // monotonic, per-graph, stale-safe

    // Draw/producer INSEPARABILITY gate (the entity-deletion device-lost fix). The
    // CBT forward draw consumes the CBT.Update compute pass output, so it may be
    // emitted ONLY into the graph where that global sim ran this frame (or, at rest,
    // would have run). Declare the update once per (graph, rgFrame); if another graph
    // already claimed it this frame (an extra extraction/preview execute a deletion
    // can spin up), THIS graph has no producer -> refuse the draw rather than emit one
    // that reads buffers no pass produced here.
    if (feature.UpdateDeclaredInGraph(graph, rgFrame))
    {
        // Already declared for THIS graph this frame (an earlier view) -> draw.
        DeclareTerrainShadow(d, feature, params);
    }
    else if (feature.ClaimUpdate(graph, rgFrame))
    {
        // Cross-graph ordering tripwire (multi-graph upload/update hazard, PR #506 ledger).
        // CBT.Update samples the heightmap this graph, but the once-per-device-frame upload
        // FLUSH (TerrainUpload) may be claimed by a different graph. An ordering edge reaches
        // only inside one graph — a pass id means nothing in another — so across graphs the
        // flush stays edge-less, with no GPU sync. If that other graph submits after this one,
        // VertexEval reads pre-copy texels while CBTUpdateSystem commits the dirty rect anyway
        // -> a one-shot streamed upload freezes stale. This never fires today (the terrain-owning
        // RenderServices builds one graph per frame, co-locating upload + update, ordered by the
        // edge added below); it is a loud tripwire for a future change that splits them.
        // Warn-once, non-fatal: surfacing the assumption beats a silent stale frame.
        if (auto* terrainFeature = rs.GetFeature<TerrainECS::TerrainRenderFeature>())
        {
            if (terrainFeature->HeightmapUploadClaimedInOtherGraph(rgFrame, graph))
            {
                static bool sWarned = false;
                if (!sWarned)
                {
                    sWarned = true;
                    Logger::Log::Error(
                        "CBT.Update claimed in a different render graph than the terrain heightmap "
                        "upload flush this frame; the edge-less upload has no cross-graph ordering, "
                        "so streamed height edits can freeze stale. The single-graph-per-frame "
                        "assumption is broken — co-locate the upload flush with CBT.Update or add a "
                        "cross-graph read edge.");
                }
            }
        }

        // The views this update culls for: this view, the other views of this graph that draw the
        // terrain, and the views derived from them (an ocean mirror). The table is in the params, so a
        // changed table makes the update below run.
        feature.BuildCullViewTable(rs, d.View.id, d.DeclaredViews(), params);

        // At rest (CBTRenderFeature::IsUpdateAtRest): the inputs match the last update's and the
        // updates since they changed split and merged nothing, so the buffers the last update
        // wrote hold this frame's tree. Declare nothing and draw from them. The frame counter and
        // this frame's params ring slot advanced above, which is what the draw reads.
        feature.ConsumeUpdateActivity();
        DeclareTerrainShadow(d, feature, params);
        if (feature.IsUpdateAtRest(params))
        {
            EmitCbtForwardDraw(d, feature);
            return;
        }

        // Quiescence gate (plan §planet-shading perf): VertexEval evaluates only MODIFIED
        // bisectors this frame (GateVertexEval = 1), unless a full-pool pass is due after init /
        // a tree re-seed / a planet-param change (GateVertexEval = 0). Consumed once here, at
        // the point the update actually records, so a change on a non-recording frame is kept.
        CBTTerrain::CBTClassifyDesc classify = feature.GetClassify();
        classify.GateVertexEval = feature.ConsumeForceVertexEval() ? 0u : 1u;
        classify.Settle = feature.RestSettle();
        classify.Census = feature.ConsumePoolCensusRequest() ? 1u : 0u;
        // Forward the bound heightmap so the update pass declares its read edge on
        // the texture VertexEval samples (plan §8 C5 — live-edit region uploads).
        const CBTTerrain::CBTActivitySlot activitySlot =
            feature.BeginUpdateActivityReadback(d.Frame, classify.GateVertexEval == 0u);
        const CBTTerrain::CBTUpdateOutputs updateOut = CBTTerrain::CBTUpdateNode::DeclareUpdatePass(
            d.Frame, feature.GetInstance(), classify, params, frameCounter,
            feature.GetBoundHeightmap(), activitySlot);

        // VertexEval samples the terrain height texture the upload flush writes, and that write
        // is invisible to the graph (bindless texture, raw copy inside the pass), so the declared
        // accesses cannot order the two. Add the edge explicitly: without it the scheduler emits
        // this whole component — the update and every draw reading its buffers — ahead of the
        // flush, which is exactly what sampling a fresh texture uninitialized looks like.
        if (auto* terrainFeature = rs.GetFeature<TerrainECS::TerrainRenderFeature>())
        {
            const Rendering::RenderGraph::RGPassId uploadPass =
                terrainFeature->GetHeightmapUploadPassRG(rgFrame, graph);
            if (uploadPass != Rendering::RenderGraph::kInvalidId && updateOut.Update.IsValid())
                d.Frame.AddOrderingEdge(Rendering::RenderGraph::RGPass{uploadPass},
                                        updateOut.Update);
        }

        // GE_CBT_VALIDATE: log the Validate kernel's error counters (CBTValidationReadback).
        static const bool kCbtValidateDbg = std::getenv("GE_CBT_VALIDATE") != nullptr;
        if (kCbtValidateDbg)
            feature.GetValidationReadback().Tick(d.Frame, device, feature.GetInstance());

        // Confirm to the extraction-side dirty-region cursor that this frame's classify
        // (with whatever dirty rect it carries) was recorded, so CBTUpdateSystem can
        // commit its log cursor rather than re-arm the rect (plan §8 C5).
        feature.NotifyUpdateRecorded();

        // Falsifiable edit trace (GE_CBT_EDIT_DEBUG): log ONCE per edit frame, at the
        // point the update is recorded WITH a non-empty dirty rect. The C1 mirage
        // (ConsumeDirtyRegion always early-returning) produced an empty rect, so this
        // line would never fire on an edit; a real edit that reaches the GPU update
        // fires it. Idle frames (empty rect) stay silent. Rect only — a per-frame
        // MODIFIED-count readback would block the declare on a GPU submission mid-graph.
        static const bool kCbtEditDebug = std::getenv("GE_CBT_EDIT_DEBUG") != nullptr;
        if (kCbtEditDebug)
        {
            const CBTTerrain::CBTClassifyDesc& c = classify;
            if (c.TexelCells.HasArea())
                Logger::Log::Info("CBT.Edit texels=({},{},{},{})", c.TexelCells.Bounds().X, c.TexelCells.Bounds().Y,
                                  c.TexelCells.Bounds().Right(), c.TexelCells.Bounds().Bottom());
            if (c.PageCells.HasArea())
                Logger::Log::Info("CBT.Edit pages=({},{},{},{})", c.PageCells.Bounds().X, c.PageCells.Bounds().Y,
                                  c.PageCells.Bounds().Right(), c.PageCells.Bounds().Bottom());
            // The sphere names the cube face each face-local rect lies on.
            for (uint32_t i = 0; i < c.SphereDirty.Count; ++i)
            {
                const CBTTerrain::SphereFaceUVRect& r = c.SphereDirty.Rects[i];
                Logger::Log::Info("CBT.Edit face={} rect=({},{},{},{})", r.Face, r.MinU, r.MinV, r.MaxU, r.MaxV);
            }
        }
    }
    else
    {
        return; // the update ran in a DIFFERENT graph this frame — no producer here.
    }

    EmitCbtForwardDraw(d, feature);
}

} // namespace GameEngine::CBTTerrainECS
