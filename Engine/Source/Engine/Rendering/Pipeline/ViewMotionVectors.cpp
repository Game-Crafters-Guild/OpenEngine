#include "Engine/Rendering/Pipeline/ViewMotionVectors.h"
#include "Engine/Rendering/Pipeline/DeformationMotionProducer.h"
#include "Engine/Rendering/Pipeline/PipelineResourceNames.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ViewTemporalHistory.h"
#include "Logger/Logger.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/NamedPushConstantWriter.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/Geometry/VertexLayoutBuilder.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include <algorithm>
#include <cstring>

namespace GameEngine::Engine::Renderer::Pipeline
{
using namespace ::GameEngine::Rendering;
namespace
{
// GLSL std140 mirror of taa_motion_vectors.vert TaaMVParams.
struct TaaMVParamsCPU
{
    float CurrViewProj[16];
    float PrevViewProj[16];
};
static_assert(sizeof(TaaMVParamsCPU) == 128, "must match taa_motion_vectors.vert TaaMVParams");

// One recorded mover draw, fully resolved at declaration.
struct MoverDraw
{
    BufferHandle CoreVB;
    BufferHandle IndexBuffer;
    // Skinned draws only: the joint/weight streams the skinned vertex stage
    // reads, and the second set for eight influences. Null where unused.
    BufferHandle JointsVB;
    BufferHandle WeightsVB;
    BufferHandle Joints1VB;
    BufferHandle Weights1VB;
    GraphicsPipelineId Pipeline;
    uint32_t IndexCount = 0;
    uint32_t FirstIndex = 0;
    int32_t VertexOffset = 0;
    uint32_t InstanceSlot = 0;
    uint32_t PrevPaletteOffset = 0;
    IndexType IndexKind = IndexType::Uint16;
    ViewMotionVectors::MoverMotionPath Path = ViewMotionVectors::MoverMotionPath::Rigid;
};

// Per stage, indexed by MoverMotionPath: its package, the debug names of its
// descriptor set and of its pipelines.
constexpr const char* kMoverPackages[] = {"Shaders/taa_motion_vectors.shaderpkg",
                                          "Shaders/taa_motion_vectors_skinned.shaderpkg",
                                          "Shaders/taa_motion_vectors_skinned8.shaderpkg"};
constexpr const char* kMoverSetNames[] = {"MotionVectors.Set0", "MotionVectors.Skinned.Set0",
                                          "MotionVectors.Skinned8.Set0"};
constexpr const char* kMoverPipelineNames[] = {"ViewMotionVectors.Stride",
                                               "ViewMotionVectors.Skinned.Stride",
                                               "ViewMotionVectors.Skinned8.Stride"};

// Adds one joint and weight stream pair to a mover pipeline's vertex input.
void AddSkinSetInput(GraphicsPipelineDesc& gd, uint32_t jointsBinding, uint32_t weightsBinding,
                     uint32_t jointsLocation, uint32_t weightsLocation)
{
    gd.VertexBindings.push_back({jointsBinding, sizeof(uint16_t) * 4u, 0u});
    gd.VertexBindings.push_back({weightsBinding, sizeof(float) * 4u, 0u});
    gd.VertexAttributes.push_back({jointsLocation, jointsBinding, Format::R16G16B16A16_UINT, 0u});
    gd.VertexAttributes.push_back({weightsLocation, weightsBinding, Format::R32G32B32A32_FLOAT, 0u});
}

} // namespace

std::optional<PipelineFormatKey> DeformationMotionFormatKey(TextureFormat depthFormat)
{
    if (depthFormat == TextureFormat{})
        return std::nullopt;
    const RenderGraph::RGAttachmentKeyInput attachments[] = {
        {0u, /*IsDepth=*/false, kMotionVectorFormat, 1u},
        {0u, /*IsDepth=*/true, depthFormat, 1u},
    };
    return RenderGraph::DeriveFormatKey(attachments, 2u, TextureFormat{});
}

bool ViewMotionVectors::DrawsMover(const Rendering::GPUInstance& instance, uint32_t viewWorldKey,
                                   bool dropEditorHidden)
{
    if (!Rendering::InstanceInColorPass(instance.flags, dropEditorHidden))
        return false;
    return viewWorldKey == 0u || Rendering::UnpackWorldKey16(instance.flags) == viewWorldKey;
}

bool ViewMotionVectors::ViewHasMovers(const RenderServices& rs, Rendering::ViewId viewId,
                                      uint64_t worldId)
{
    if (rs.HasUnversionedMotion(viewId))
        return true;
    const auto movers = rs.GetFrameMovers();
    if (movers.empty())
        return false;
    const auto* scene = rs.GetGPUScene();
    if (scene == nullptr)
        return true;
    const uint32_t viewWorldKey = worldId != 0u ? Rendering::PackWorldKey16(worldId) : 0u;
    const auto* view = rs.Views().FindViewDesc(viewId);
    const bool dropEditorHidden = view != nullptr && view->DropsEditorHidden();
    const auto& instances = scene->GetInstances();
    for (const auto& mover : movers)
    {
        if (mover.InstanceIndex < instances.size() &&
            DrawsMover(instances[mover.InstanceIndex], viewWorldKey, dropEditorHidden))
            return true;
    }
    return false;
}

ViewMotionVectors::MoverMotionPath ViewMotionVectors::ClassifyMoverMotionPath(
    VertexAttributeFlags vertexFlags, bool paletteActive, const MeshGPUEntryBindings& bindings,
    bool skinnedStaged, bool skinned8Staged)
{
    // No live palette: the instance transform carries all of this mover's
    // motion, which is exactly right for a bind-pose skinned mesh being moved.
    if (!paletteActive)
        return MoverMotionPath::Rigid;

    // Everything below deforms this frame, so the rigid stage would raster the
    // BIND POSE against skinned prepass depth. Under reverse-Z GreaterOrEqual
    // that still passes wherever the two surfaces coincide, and the exact MV it
    // writes overrides the resolve's camera reprojection — worse than not
    // drawing at all. Skipping leaves the MV clear sentinel, so those pixels
    // reproject analytically: conservative, but never wrong about the surface.
    if (!bindings.jointsVB.IsValid() || !bindings.weightsVB.IsValid())
        return MoverMotionPath::Skip;

    const bool hasJoints1 = HasFlag(vertexFlags, VertexAttributeFlags::HasJoints1);
    const bool hasWeights1 = HasFlag(vertexFlags, VertexAttributeFlags::HasWeights1);
    if (!hasJoints1 && !hasWeights1)
        return skinnedStaged ? MoverMotionPath::Skinned : MoverMotionPath::Skip;

    // SKINNED_8: the world and prepass stages blend both influence sets, and
    // the weights of one set do not sum to one. Only the stage that reads both
    // sets reproduces that surface; a half-declared or unbound set has none.
    if (hasJoints1 && hasWeights1 && bindings.joints1VB.IsValid() &&
        bindings.weights1VB.IsValid() && skinned8Staged)
        return MoverMotionPath::Skinned8;
    return MoverMotionPath::Skip;
}

RenderGraph::RGTexture ViewMotionVectors::Declare(ViewDeclare& d)
{
    if (const auto existing = d.ResolveTexture(Names::View::MotionVectors); existing.IsValid())
        return existing;
    const uint32_t w = d.RenderWidth;
    const uint32_t h = d.RenderHeight;
    if (w == 0 || h == 0 || !d.ViewDepth.IsValid())
        return {};
    const bool letterboxed = d.Services.Views().GetViewLetterbox(d.View.id).active;
    auto* device = d.Services.GetDevice();
    if (!device || (!letterboxed && !EnsureLoaded(device))) return {};
    // The independent history exists with AA off too. Advance is idempotent
    // with ViewParamsUpload, so both use the same rendered-frame sample pair.
    const ViewTemporalEndpoints endpoints = AdvanceViewTemporalEndpoints(d.Services, d.View.id, d.Frame);
    const ViewTemporalSample& current = endpoints.Current;
    const ViewTemporalSample* previous = endpoints.Previous;
    const bool previousValid = endpoints.PreviousValid;
    const uint64_t frameIndex = d.Frame.FrameIndex();
    TextureDesc mvDesc{};
    mvDesc.width = w;
    mvDesc.height = h;
    mvDesc.mipLevels = 1;
    mvDesc.arrayLayers = 1;
    mvDesc.sampleCount = 1;
    mvDesc.format = static_cast<uint32_t>(kMotionVectorFormat);
    mvDesc.usage = static_cast<uint32_t>(TextureUsage::RenderTarget) |
                   static_cast<uint32_t>(TextureUsage::ShaderResource);
    mvDesc.debugName = "View.MotionVectors";
    const RenderGraph::RGTexture mvTex = d.Frame.CreateTexture(d.PassName("MotionVectors").c_str(), mvDesc);

    if (!mvTex.IsValid()) return {};

    // The deforming-motion producer. It draws the surfaces the mover lane
    // cannot reproduce, and it runs FIRST because whichever producer runs owns
    // the clear: the mover writes that follow load into its image rather than
    // erasing it. A view it refuses records nothing, and the mover pass below
    // clears the target itself.
    const bool producedDeformation = DeclareDeformationMotion(d, mvTex, previous, previousValid, current);
    if (producedDeformation)
        d.Services.TemporalHistory().MarkDeformationMotionDrawn(d.View.id, frameIndex);

    if (letterboxed)
    {
        // Mover rasterization assumes a full viewport, and the producer
        // refuses a letterboxed view for the same reason, so nothing writes
        // exact motion here. The clear sentinel lets temporal consumers use
        // analytic camera reprojection instead.
        d.Frame.AddPass(d.PassName("MotionVectors").c_str(), Rendering::PassPhase::kDefault,
            [&](RenderGraph::RGPassBuilder& p)
            {
                RenderGraph::RGAttachmentOps ops{};
                ops.Load = RenderGraph::RGLoadOp::Clear;
                ops.Store = RenderGraph::RGStoreOp::Store;
                ops.Clear.Color =
                    ColorLinear(kMotionVectorSentinelDelta, kMotionVectorSentinelDelta, 0.0f, 0.0f);
                p.AttachColor(0, mvTex, ops);
            }, [](RenderGraph::RGContext&) {});
        d.PublishTexture(Names::View::MotionVectors, mvTex);
        return mvTex;
    }
    // ── Movers MV pass ─────────────────────────────────────────────────────
    // Exact per-instance motion for everything whose transform changed OR whose
    // pose deformed this frame. World-key gated (multi-world editor: a Game
    // View and the Scene View share the frame). A mover whose exact motion this
    // pass cannot reproduce is dropped rather than approximated — see
    // ClassifyMoverMotionPath.
    auto* scene = d.Services.GetGPUScene();
    auto& meshReg = d.Services.GetMeshGPURegistry();
    std::vector<MoverDraw> draws;
    const auto movers = d.Services.GetFrameMovers();
    // Last frame's palette ring. Absent on the first frame and after a device
    // rebuild; the skinned draws then evaluate both endpoints at the current
    // pose (zero pose motion) rather than sampling undefined memory.
    auto& paletteAtlas = d.Services.GetSkinPaletteAtlas();
    const bool prevPaletteValid = paletteAtlas.HasPreviousFrame();
    const BufferHandle paletteBuf = paletteAtlas.GetBuffer();
    const BufferHandle prevPaletteBuf =
        prevPaletteValid ? paletteAtlas.GetPreviousBuffer() : paletteBuf;
    const size_t paletteBytes = paletteAtlas.GetCapacityBytes();
    // Rings grow independently, so the previous slot's extent is its own.
    const size_t prevPaletteBytes =
        prevPaletteValid ? paletteAtlas.GetPreviousCapacityBytes() : paletteBytes;
    uint32_t viewWorldKey = 0u;
    bool dropEditorHidden = false;
    if (const auto* vd = d.Services.Views().FindViewDesc(d.View.id))
    {
        if (vd->worldId != 0)
            viewWorldKey = Rendering::PackWorldKey16(vd->worldId);
        dropEditorHidden = vd->DropsEditorHidden();
    }
    if (scene != nullptr && !movers.empty())
    {
        auto* dev = d.Services.GetDevice();
        draws.reserve(movers.size());
        const auto& instances = scene->GetInstances();
        const SkinnedPoseChoice& poseChoice = d.Services.GetGPUAnimationDataStore().GetPoseChoice();
        for (const auto& mover : movers)
        {
            if (mover.InstanceIndex >= instances.size())
                continue;
            if (!DrawsMover(instances[mover.InstanceIndex], viewWorldKey, dropEditorHidden))
                continue;
            // A pose that the skinning dispatch left out is outside the planes of every color slice, this view's too,
            // so its draw writes no pixel; its range of the ring holds no current pose.
            if (mover.SkinPaletteOffset != 0u && poseChoice.IsSkippedThisFrame(mover.SkinPaletteOffset))
                continue;
            // The two lanes must not both write one pixel. An instance whose
            // material deforms is covered by the producer, which composes its
            // transform motion, its skin pose and its deformation into ONE pair of endpoints;
            // writing it here as well would put two vectors on the same pixel
            // and let record order decide which survives.
            if (producedDeformation &&
                d.Services.Materials().SupportsDeformationMotionAt(
                    instances[mover.InstanceIndex].materialIndex))
                continue;
            const MeshGPUEntry* entry = meshReg.Find(mover.MeshHandle);
            if (entry == nullptr || entry->indexCount == 0)
                continue;
            MeshGPUEntryBindings bindings{};
            if (!meshReg.TryGetDrawableBindings(*entry, bindings))
                continue;
            const auto vertexFlags = static_cast<VertexAttributeFlags>(entry->bucketKey);
            const uint32_t stride = CoreVertexStride(vertexFlags);
            if (stride == 0)
                continue;
            const MoverMotionPath path = ClassifyMoverMotionPath(
                vertexFlags, mover.SkinPaletteOffset != 0u, bindings,
                !Stage(MoverMotionPath::Skinned).VertexSpv.empty(),
                !Stage(MoverMotionPath::Skinned8).VertexSpv.empty());
            if (path == MoverMotionPath::Skip)
                continue;
            const GraphicsPipelineId pso = GetOrCreateMVPipeline(dev, stride, path);
            if (!pso.IsValid())
                continue;
            MoverDraw draw{};
            draw.CoreVB = bindings.coreVB;
            draw.IndexBuffer = bindings.indexBuffer;
            draw.Pipeline = pso;
            draw.IndexCount = entry->indexCount;
            draw.FirstIndex = entry->firstIndex;
            draw.VertexOffset = static_cast<int32_t>(entry->vertexOffset);
            draw.InstanceSlot = mover.InstanceIndex;
            draw.IndexKind = static_cast<IndexType>(bindings.indexType);
            draw.Path = path;
            if (path == MoverMotionPath::Skinned8)
            {
                draw.Joints1VB = bindings.joints1VB;
                draw.Weights1VB = bindings.weights1VB;
            }
            if (path != MoverMotionPath::Rigid)
            {
                draw.JointsVB = bindings.jointsVB;
                draw.WeightsVB = bindings.weightsVB;
                // No previous-frame atlas at all is the same statement as "this
                // instance had no pose last frame": the stage must evaluate its
                // previous endpoint at the CURRENT pose, not index a ring that
                // either does not exist or belonged to another runtime.
                draw.PrevPaletteOffset = prevPaletteValid
                                             ? mover.PrevSkinPaletteOffset
                                             : RenderServices::kNoPreviousSkinPalette;
            }
            draws.push_back(draw);
        }
    }

    // Raster-domain camera for the MV pass (bit-identical to the world/depth
    // seams: the frozen NDC offsets guarantee it) + the unjittered MV domain.
    auto camAlloc = d.Frame.AllocUpload<Rendering::CameraData>();
    auto mvParamsAlloc = d.Frame.AllocUpload<TaaMVParamsCPU>();
    if (!camAlloc.Valid() || !mvParamsAlloc.Valid())
        return {};
    *camAlloc.Ptr =
        d.Services.Views().ResolveJitteredCameraData(d.View.id, frameIndex, w, h);
    const TemporalReprojection reprojection = ResolveTemporalReprojection(current.Camera, previous->Camera);
    std::memcpy(mvParamsAlloc.Ptr->CurrViewProj, reprojection.CurrentViewProj.Data(), sizeof(float) * 16);
    std::memcpy(mvParamsAlloc.Ptr->PrevViewProj, reprojection.PreviousViewProj.Data(), sizeof(float) * 16);

    const auto sceneRG = scene != nullptr ? scene->ImportFrameResources(d.Frame)
                                          : GPUScene::GPUSceneFrameRG{};
    const uint32_t instanceRangeBytes =
        scene != nullptr ? scene->GetInstanceCount() * static_cast<uint32_t>(sizeof(GPUInstance))
                         : 0u;

    d.Frame.AddPass(
        d.PassName("MotionVectors").c_str(), Rendering::PassPhase::kDefault,
        [&](RenderGraph::RGPassBuilder& p)
        {
            RenderGraph::RGAttachmentOps colorOps{};
            // One owner clears. When the deformer producer ran it already
            // cleared and filled its surfaces, so these writes must LOAD —
            // clearing here would erase exactly the vectors it just produced.
            colorOps.Load = producedDeformation ? RenderGraph::RGLoadOp::Load
                                                : RenderGraph::RGLoadOp::Clear;
            colorOps.Store = RenderGraph::RGStoreOp::Store;
            colorOps.Clear.Color =
                ColorLinear(kMotionVectorSentinelDelta, kMotionVectorSentinelDelta, 0.0f, 0.0f);
            p.AttachColor(0, mvTex, colorOps);
            RenderGraph::RGAttachmentOps depthOps{};
            depthOps.Load = RenderGraph::RGLoadOp::Load;
            p.AttachDepth(d.ViewDepth, depthOps, RenderGraph::RGDepthAccess::ReadOnly);
            if (sceneRG.Instances.IsValid())
                p.Read(sceneRG.Instances, RenderGraph::RGBufferRead::Storage);
        },
        [this, draws = std::move(draws), sceneRG, camAlloc, mvParamsAlloc, instanceRangeBytes,
         paletteBuf, prevPaletteBuf, paletteBytes, prevPaletteBytes, w, h](RenderGraph::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            auto* cl = ctx.Cmd;
            if (!dev || !cl || draws.empty() || !Stage(MoverMotionPath::Rigid).Meta)
                return;
            const BufferHandle instanceBuf =
                sceneRG.Instances.IsValid() ? ctx.GetBuffer(sceneRG.Instances) : BufferHandle{};
            if (!instanceBuf.IsValid() || instanceRangeBytes == 0)
                return;

            cl->SetViewport(0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h));
            cl->SetScissor(0, 0, w, h);

            // A set-0 layout is known only after the stage's PSO is interned, so
            // only a stage with draws this frame gets a set: a set built without
            // a layout gives the device an empty layout.
            std::array<DescriptorSetHandle, kMoverStageCount> sets{};
            for (size_t stageIndex = 0; stageIndex < kMoverStageCount; ++stageIndex)
            {
                const auto path = static_cast<MoverMotionPath>(stageIndex);
                MoverStage& stage = m_Stages[stageIndex];
                const bool skinned = path != MoverMotionPath::Rigid;
                const bool used = std::any_of(draws.begin(), draws.end(),
                                              [path](const MoverDraw& d) { return d.Path == path; });
                if (!used || !stage.Meta ||
                    (skinned && (!paletteBuf.IsValid() || !prevPaletteBuf.IsValid())))
                    continue;
                DescriptorSetDesc setDesc{};
                setDesc.layout = stage.Set0Layout;
                setDesc.transient = true;
                setDesc.debugName = kMoverSetNames[stageIndex];
                const DescriptorSetHandle set = dev->CreateDescriptorSet(setDesc);
                // Reflection names UBOs and SSBOs with an instance name by that
                // instance ("Cam"/"MV"/"BonePaletteAtlas"), and a block without
                // one by its block name ("GPUInstances"). TryAdd + warn-once: a
                // silently skipped write here is an unwritten descriptor —
                // black output at best, undefined access at worst.
                NamedDescriptorWriter wd(dev, set, *stage.Meta, 0);
                bool ok = true;
                ok &= wd.TryAddStorageBuffer("GPUInstances", instanceBuf, 0, instanceRangeBytes);
                ok &= wd.TryAddUniformBuffer("Cam", camAlloc.Buffer, camAlloc.Offset,
                                             sizeof(Rendering::CameraData));
                ok &= wd.TryAddUniformBuffer("MV", mvParamsAlloc.Buffer, mvParamsAlloc.Offset,
                                             sizeof(TaaMVParamsCPU));
                if (skinned)
                {
                    ok &= wd.TryAddStorageBuffer("BonePaletteAtlas", paletteBuf, 0, paletteBytes);
                    ok &= wd.TryAddStorageBuffer("PrevBonePaletteAtlas", prevPaletteBuf, 0,
                                                 prevPaletteBytes);
                }
                if (!ok)
                {
                    if (!stage.WarnedBindingMismatch)
                    {
                        stage.WarnedBindingMismatch = true;
                        Logger::Log::Error("ViewMotionVectors: descriptor name mismatch vs {} "
                                           "reflection: its movers are skipped (they would draw "
                                           "with unwritten descriptors)",
                                           kMoverPackages[stageIndex]);
                    }
                    continue;
                }
                wd.Flush();
                sets[stageIndex] = set;
            }

            GraphicsPipelineId lastPso{};
            BufferHandle lastVB{};
            BufferHandle lastIB{};
            BufferHandle lastJointsVB{};
            BufferHandle lastWeightsVB{};
            BufferHandle lastJoints1VB{};
            BufferHandle lastWeights1VB{};
            IndexType lastIndexKind = IndexType::Uint16;
            bool first = true;
            for (const MoverDraw& draw : draws)
            {
                // A draw whose set could not be built must be dropped, not
                // demoted: its PSO expects exactly that set's bindings.
                const DescriptorSetHandle drawSet = sets[static_cast<size_t>(draw.Path)];
                if (!drawSet.IsValid())
                    continue;
                if (first || !(draw.Pipeline == lastPso))
                {
                    const PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(draw.Pipeline);
                    if (!pipe.IsValid())
                        continue;
                    cl->SetPipeline(pipe);
                    cl->BindDescriptorSet(0, drawSet, pipe);
                    lastPso = draw.Pipeline;
                }
                if (draw.Path != MoverMotionPath::Rigid &&
                    (first || !(draw.JointsVB == lastJointsVB) ||
                     !(draw.WeightsVB == lastWeightsVB)))
                {
                    cl->SetVertexBuffer(draw.JointsVB, Rendering::VertexBinding::Joints);
                    cl->SetVertexBuffer(draw.WeightsVB, Rendering::VertexBinding::Weights);
                    lastJointsVB = draw.JointsVB;
                    lastWeightsVB = draw.WeightsVB;
                }
                if (draw.Path == MoverMotionPath::Skinned8 &&
                    (first || !(draw.Joints1VB == lastJoints1VB) ||
                     !(draw.Weights1VB == lastWeights1VB)))
                {
                    cl->SetVertexBuffer(draw.Joints1VB, Rendering::VertexBinding::Joints1);
                    cl->SetVertexBuffer(draw.Weights1VB, Rendering::VertexBinding::Weights1);
                    lastJoints1VB = draw.Joints1VB;
                    lastWeights1VB = draw.Weights1VB;
                }
                if (first || !(draw.CoreVB == lastVB))
                {
                    cl->SetVertexBuffer(draw.CoreVB, 0);
                    lastVB = draw.CoreVB;
                }
                if (first || !(draw.IndexBuffer == lastIB) || draw.IndexKind != lastIndexKind)
                {
                    cl->SetIndexBuffer(draw.IndexBuffer, draw.IndexKind);
                    lastIB = draw.IndexBuffer;
                    lastIndexKind = draw.IndexKind;
                }
                first = false;
                // Layouts are per-shader, so each draw writes through its own
                // stage's meta even though the block's members are identical.
                const ShaderMeta& pcMeta = *Stage(draw.Path).Meta;
                if (!pcMeta.PushConstants.empty())
                {
                    NamedPushConstantWriter pcw(pcMeta, pcMeta.PushConstants[0].Name);
                    if (pcw.IsValid())
                    {
                        pcw.Add("uInstanceSlot", draw.InstanceSlot);
                        // Written for rigid draws too: the push-constant block is
                        // shared by both variants, and a member left unwritten is
                        // undefined data in the block.
                        pcw.Add("uPrevPaletteOffset", draw.PrevPaletteOffset);
                        pcw.Flush(cl);
                    }
                }
                cl->DrawIndexed(draw.IndexCount, 1, draw.FirstIndex, draw.VertexOffset, 0);
            }
        });

    d.PublishTexture(Names::View::MotionVectors, mvTex);
    return mvTex;
}

GraphicsPipelineId ViewMotionVectors::GetOrCreateMVPipeline(IDevice* device, uint32_t strideBytes,
                                                         MoverMotionPath path)
{
    if (device == nullptr || m_MVFragmentSpv.empty())
        return {};
    MoverStage& stage = Stage(path);
    if (stage.VertexSpv.empty())
        return {};
    const MVPipelineKey key{strideBytes, path};
    if (const GraphicsPipelineId* cached = m_MVPipelines.Find(key))
        return *cached;

    GraphicsPipelineDesc gd{};
    gd.Kind = GraphicsPipelineKind::VertexFragment;
    gd.VertexShader = std::make_shared<const std::vector<uint8_t>>(stage.VertexSpv);
    gd.PixelShader = std::make_shared<const std::vector<uint8_t>>(m_MVFragmentSpv);
    gd.DebugName = kMoverPipelineNames[static_cast<size_t>(path)] + std::to_string(strideBytes);
    // Cull none: the mover set is tiny and this sidesteps per-instance
    // mirrored-winding handling entirely; the read-only GreaterOrEqual depth
    // test against the prepass depth keeps only the visible surface.
    gd.Rasterization.cullMode = CullModeFlagBits::None;
    gd.DepthStencil.depthTestEnable = true;
    gd.DepthStencil.depthWriteEnable = false;
    gd.DepthStencil.depthCompareOp = ReverseZ::kNearerOrEqual;
    DynamicStateInfo dyn{};
    dyn.states = {DynamicState::Viewport, DynamicState::Scissor};
    gd.DynamicState = dyn;
    // Position-only vertex input over the bucket's interleaved core stream
    // (position always leads at offset 0; stride varies per bucket). The
    // skinned stages add the joint/weight streams at the engine-wide
    // VertexBinding/VertexLocation slots so the mesh registry's existing
    // buffers bind unchanged.
    gd.VertexBindings = {{Rendering::VertexBinding::Core, strideBytes, 0u}};
    gd.VertexAttributes = {
        {Rendering::VertexLocation::Position, Rendering::VertexBinding::Core,
         Format::R32G32B32_FLOAT, 0u}};
    if (path != MoverMotionPath::Rigid)
        AddSkinSetInput(gd, Rendering::VertexBinding::Joints, Rendering::VertexBinding::Weights,
                        Rendering::VertexLocation::Joints, Rendering::VertexLocation::Weights);
    if (path == MoverMotionPath::Skinned8)
        AddSkinSetInput(gd, Rendering::VertexBinding::Joints1, Rendering::VertexBinding::Weights1,
                        Rendering::VertexLocation::Joints1, Rendering::VertexLocation::Weights1);

    if (stage.Meta)
    {
        auto patchLayout = [&stage](uint32_t setIndex, DescriptorSetLayoutDesc& dsl)
        {
            if (setIndex == 0)
                stage.Set0Layout = dsl;
        };
        std::string err;
        MaterialHelper::ApplyShaderMetaToGraphicsDesc(*device, *stage.Meta, gd,
                                                      MaterialBuilder::MergeMode::Auto,
                                                      {true, 128}, patchLayout, &err);
    }
    const GraphicsPipelineId id = device->InternGraphicsPipeline(std::move(gd));
    m_MVPipelines.InsertOrAssign(key, id);
    return id;
}

bool ViewMotionVectors::EnsureLoaded(IDevice* device)
{
    static_assert(std::size(kMoverPackages) == kMoverStageCount &&
                      std::size(kMoverSetNames) == kMoverStageCount &&
                      std::size(kMoverPipelineNames) == kMoverStageCount,
                  "each mover stage has one package, one set name and one pipeline name");
    static_assert(static_cast<size_t>(MoverMotionPath::Skip) == kMoverStageCount,
                  "the stage paths come first in MoverMotionPath, so Stage() never sees Skip");
    MoverStage& rigid = Stage(MoverMotionPath::Rigid);
    bool mvOk = !rigid.VertexSpv.empty();
    if (!mvOk)
    {
        const char* packagePath = kMoverPackages[static_cast<size_t>(MoverMotionPath::Rigid)];
        ShaderPackage pkg{};
        std::string loadErr;
        if (LoadShaderPkg(packagePath, device->PreferredShaderSource(), pkg, &loadErr))
        {
            auto itVs = pkg.stageBytes.find("vs");
            auto itFs = pkg.stageBytes.find("fs");
            if (itVs != pkg.stageBytes.end() && itFs != pkg.stageBytes.end())
            {
                rigid.VertexSpv = std::move(itVs->second);
                m_MVFragmentSpv = std::move(itFs->second);
                rigid.Meta = std::make_unique<ShaderMeta>(std::move(pkg.meta));
                mvOk = true;
            }
            else
                loadErr = "no vs or fs stage";
        }
        // No mover pass runs without this stage; the warning comes once.
        if (!mvOk && !rigid.WarnedUnstaged)
        {
            rigid.WarnedUnstaged = true;
            LOG_WARNING("ViewMotionVectors: failed to load {} ({}): no mover writes its motion",
                        packagePath, loadErr);
        }
    }

    // Skinned movers. Not part of the ShadersLoaded latch: an unstaged skinned
    // package must not stop the rigid movers pass from running.
    LoadSkinnedStage(device, MoverMotionPath::Skinned);
    LoadSkinnedStage(device, MoverMotionPath::Skinned8);
    return mvOk;
}

void ViewMotionVectors::LoadSkinnedStage(IDevice* device, MoverMotionPath path)
{
    MoverStage& stage = Stage(path);
    if (!stage.VertexSpv.empty())
        return;
    const char* packagePath = kMoverPackages[static_cast<size_t>(path)];
    ShaderPackage pkg{};
    std::string loadErr;
    if (LoadShaderPkg(packagePath, device->PreferredShaderSource(), pkg, &loadErr))
    {
        if (auto itVs = pkg.stageBytes.find("vs"); itVs != pkg.stageBytes.end() && !itVs->second.empty())
        {
            stage.VertexSpv = std::move(itVs->second);
            stage.Meta = std::make_unique<ShaderMeta>(std::move(pkg.meta));
            return;
        }
        loadErr = "no vs stage";
    }
    // Its movers then fall back to the analytic camera reprojection.
    if (stage.WarnedUnstaged)
        return;
    stage.WarnedUnstaged = true;
    LOG_WARNING("ViewMotionVectors: failed to load {} ({}): its skinned movers fall back to camera "
                "reprojection",
                packagePath, loadErr);
}
} // namespace GameEngine::Engine::Renderer::Pipeline
