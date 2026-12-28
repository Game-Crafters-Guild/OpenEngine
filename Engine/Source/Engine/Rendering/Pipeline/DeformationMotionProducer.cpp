#include "Engine/Rendering/Pipeline/DeformationMotionProducer.h"

#include "DeformationMotionViewClassifier.h"
#include "PreviousSkinPoses.h"
#include "Engine/Rendering/DeformationMotionParams.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/PassBindingContext.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkinPaletteAtlas.h"
#include "Engine/Rendering/ViewTemporalHistory.h"
#include "Logger/Logger.h"
#include "Rendering/Core/GPUScene.h"

#include <algorithm>
#include <cstring>
#include <span>
#include <string>

namespace GameEngine::Engine::Renderer::Pipeline
{
using SlicePhase = ::GameEngine::Rendering::GPUDrawStreamBuilder::SlicePhase;

namespace
{
std::string ViewLabel(const Rendering::ViewDesc& view)
{
    const std::string id = "view " + std::to_string(static_cast<uint32_t>(view.id));
    if (view.debugName == nullptr || view.debugName[0] == '\0')
        return id;
    return std::string("\"") + view.debugName + "\" (" + id + ")";
}

// One line per view each time its state changes, so a line is never left
// standing after the view moved on. "Nothing in the view deforms" logs nothing
// and keeps the last state: it is the ordinary state of most views, and a view
// whose trees leave and re-enter the frame has nothing new to say. A view the
// user can change (letterboxed, multisampled) is a warning; the expected
// states are information.
void LogStateChange(ViewDeclare& view, DeformationMotionRefusal refusal)
{
    if (refusal == DeformationMotionRefusal::NoDeformingMaterial)
        return;
    uint8_t& logged = view.Services.Views().PerView(view.View.id).DeformationMotionLogged;
    if (logged == static_cast<uint8_t>(refusal))
        return;
    logged = static_cast<uint8_t>(refusal);
    const std::string label = ViewLabel(view.View);
    switch (refusal)
    {
    case DeformationMotionRefusal::None:
        Logger::Log::Info("Deformation motion: {} writes exact motion vectors for its deforming meshes.",
                          label);
        break;
    case DeformationMotionRefusal::NoRenderedHistory:
        Logger::Log::Info("Deformation motion: {} writes no exact motion vectors for its deforming "
                          "meshes yet, because {}.",
                          label, DeformationMotionRefusalReason(refusal));
        break;
    case DeformationMotionRefusal::CompatibilityProfile:
        Logger::Log::Info("Deformation motion: {} writes no exact motion vectors for its deforming "
                          "meshes, because {}.",
                          label, DeformationMotionRefusalReason(refusal));
        break;
    default:
        Logger::Log::Warning("Deformation motion: {} writes no exact motion vectors for its deforming "
                             "meshes, because {}. They reproject from the camera alone.",
                             label, DeformationMotionRefusalReason(refusal));
        break;
    }
}

// Instance names of the two buffers of Shaders/Includes/deformation_motion_skin.glsl.
// bone_palette.glsl reads the previous palette by the name PrevBonePaletteAtlas.
constexpr const char* kPreviousPaletteBlockName = "PrevBonePaletteAtlas";
constexpr const char* kPreviousSkinPosesBlockName = "MotionPreviousSkinPoses";
// The instance index of the entry that stands for "no pose": above every real index, so no instance matches it.
constexpr uint32_t kNoInstanceIndex = ~0u;

// A mover whose previous endpoint takes last frame's pose: its palette is live, it had a pose last
// frame, and its material is in the deformer lane.
bool HasPreviousSkinPose(const RenderServices::FrameMoverRecord& mover,
                         std::span<const Rendering::GPUInstance> instances, const MaterialSystem& materials)
{
    return mover.SkinPaletteOffset != 0u && mover.PrevSkinPaletteOffset != RenderServices::kNoPreviousSkinPalette &&
           mover.InstanceIndex < instances.size() &&
           materials.SupportsDeformationMotionAt(instances[mover.InstanceIndex].materialIndex);
}

// Uploads the sorted previous skin poses of the frame. With none, one entry that matches no instance,
// so the binding always holds a "no previous pose" answer.
DeformationMotionSkinHistory UploadSkinHistory(ViewDeclare& view)
{
    RenderServices& services = view.Services;
    const SkinPaletteAtlas& atlas = services.GetSkinPaletteAtlas();
    const bool previousAtlas = atlas.HasPreviousFrame();
    DeformationMotionSkinHistory history{};
    history.PreviousPalette = previousAtlas ? atlas.GetPreviousBuffer() : atlas.GetBuffer();

    const Rendering::GPUScene* scene = services.GetGPUScene();
    const std::span<const Rendering::GPUInstance> instances =
        scene != nullptr ? std::span<const Rendering::GPUInstance>(scene->GetInstances())
                         : std::span<const Rendering::GPUInstance>{};
    PreviousSkinPoseList poses;
    if (previousAtlas)
        CollectPreviousSkinPoses(services.GetFrameMovers(), instances, services.Materials(), poses);
    if (poses.Empty())
        poses.PushBack({kNoInstanceIndex, RenderServices::kNoPreviousSkinPalette});

    const uint64_t bytes = poses.Size() * sizeof(PreviousSkinPose);
    const auto upload = view.Frame.AllocUpload(bytes);
    if (upload.Ptr == nullptr)
        return history;
    std::memcpy(upload.Ptr, poses.begin(), bytes);
    history.PreviousPoses = upload.Buffer;
    history.PreviousPosesBufferOffset = upload.Offset;
    history.PreviousPosesBytes = bytes;
    return history;
}
} // namespace

void CollectPreviousSkinPoses(std::span<const RenderServices::FrameMoverRecord> movers,
                              std::span<const Rendering::GPUInstance> instances, const MaterialSystem& materials,
                              PreviousSkinPoseList& poses)
{
    poses.Clear();
    for (const auto& mover : movers)
    {
        if (HasPreviousSkinPose(mover, instances, materials))
            poses.PushBack({mover.InstanceIndex, mover.PrevSkinPaletteOffset});
    }
    // The shader searches the list by instance index, so it is sorted and holds each index once.
    std::sort(poses.begin(), poses.end(), [](const PreviousSkinPose& a, const PreviousSkinPose& b)
              { return a.InstanceIndex < b.InstanceIndex; });
    const PreviousSkinPose* last = std::unique(poses.begin(), poses.end(),
                                               [](const PreviousSkinPose& a, const PreviousSkinPose& b)
                                               { return a.InstanceIndex == b.InstanceIndex; });
    poses.Resize(static_cast<size_t>(last - poses.begin()), {});
}

void BindDeformationMotionSkinHistory(const DeformationMotionSkinHistory& history, ResolvedPassResources& resources)
{
    if (history.PreviousPalette.IsValid())
        resources.Buffers.PushBack({HashStringId(kPreviousPaletteBlockName), history.PreviousPalette, 0, 0});
    if (history.PreviousPoses.IsValid())
        resources.Buffers.PushBack({HashStringId(kPreviousSkinPosesBlockName), history.PreviousPoses,
                                    history.PreviousPosesBufferOffset, history.PreviousPosesBytes});
}

bool DeclareDeformationMotion(ViewDeclare& view, Rendering::RenderGraph::RGTexture target,
                              const ViewTemporalSample* previous, bool previousValid,
                              const ViewTemporalSample& current)
{
    if (!target.IsValid() || !view.ViewDepth.IsValid())
        return false;

    // A refused view records nothing and declares no pass, and the mover lane
    // owns its target as it does on a view with nothing deforming. The deforming subset is
    // derived alongside the batch keys, so asking costs a lookup.
    auto& drawBuilder = view.Services.GetWorldDrawBuilder();
    auto* streams = view.Services.GetDrawStreamBuilder();
    const uint32_t viewId = static_cast<uint32_t>(view.View.id);
    DeformationMotionViewState state{};
    state.CompatibilityProfile = view.Services.GetProfile().IsCompat();
    state.Letterboxed = view.Services.Views().GetViewLetterbox(view.View.id).active;
    state.DepthSampleCount = view.Frame.Graph().ResourceDesc(view.ViewDepth.Id).SampleCount;
    state.HasDeformingBatchKeys = !drawBuilder.GetBatchKeys(view.View.id, WorldDrawBuilder::KeySpan::Deforming).empty();
    state.HasContributorMotionHeads = view.Services.HasDepthCommands(view.View.id, DepthPassType::DeformationMotion);
    // The entity motion variant declares the validity binding unconditionally, so
    // a view with deforming entities whose history is not allocated must record
    // nothing rather than draw with an unwritten descriptor.
    state.HasRenderedHistory =
        streams != nullptr && streams->GetRenderedHistoryForRead(viewId).IsValid();
    const DeformationMotionRefusal refusal = ClassifyDeformationMotionView(state);
    LogStateChange(view, refusal);
    if (refusal != DeformationMotionRefusal::None)
        return false;

    DeformationMotionEndpoint endpoint{};
    endpoint.Previous = previous;
    endpoint.PreviousValid = previousValid;
    endpoint.Current = &current;
    endpoint.SkinHistory = UploadSkinHistory(view);

    // Phase A owns the clear. The pass returns invalid when the endpoint pair
    // is not differenceable, which is the discontinuity policy's "no draw".
    const auto phaseA = view.Services.AddDeformationMotionPassForView(
        view.Frame, view.View.id, target, view.ViewDepth, endpoint, /*clearTarget=*/true,
        SlicePhase::A);
    if (!phaseA.IsValid())
        return false;

    // The occlusion-recovery generation, consumed symmetrically with the
    // prepass: a deforming instance revealed in phase B is not left on the
    // sentinel. It loads — it completes phase A's image rather than replacing
    // it — and needs no ordering of its own against phase A's writes, because
    // the depth both test against is already the frame's final depth. Declared
    // only when the view published phase-B ranges at all; every non-HZB view
    // publishes none.
    if (streams != nullptr && streams->HasPublishedRangesForPhase(
            viewId, ::GameEngine::Rendering::GPUDrawStreamBuilder::kCascadeIndexNone, SlicePhase::B))
    {
        view.Services.AddDeformationMotionPassForView(view.Frame, view.View.id, target,
                                                      view.ViewDepth, endpoint,
                                                      /*clearTarget=*/false, SlicePhase::B);
    }
    return true;
}

} // namespace GameEngine::Engine::Renderer::Pipeline
