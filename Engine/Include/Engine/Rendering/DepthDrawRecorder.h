// DepthDrawRecorder.h
// The shared depth-draw executor, extracted out of RenderServices as a free
// function over an injected dependency bundle (design s3-depth-executor-2026-07).
// Records the depth/shadow draws for one already-declared pass into the passed-in
// RGContext. Both the RenderServices world depth prepass and every
// ShadowMapRenderFeature shadow family call this from their pass exec lambda.
// The header deliberately does NOT include RenderServices.h — the recorder has no
// RenderServices dependency; the caller hands in the resolved subsystem
// references through DepthDrawServices.
#pragma once

#include "Engine/Rendering/DepthPassTypes.h" // DepthOnlyPassParamsRG (+ RGContext, GPUDrawStreamBuilder, IDevice, CullModeFlags)
#include "Engine/Rendering/DrawCommand.h"
#include "Engine/Rendering/ParallaxReliefDepth.h"
#include "Engine/Rendering/WorldDrawBuilder.h"
#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Types/FlatMap.h"

#include <cassert>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>

namespace GameEngine
{
namespace Rendering
{
class GPUScene;
class MeshGPURegistry;
struct MeshGPUEntry;
struct MeshGPUEntryBindings;
} // namespace Rendering

namespace Engine::Renderer
{
class CpuDrawStreamBuilder;
class DepthDrawPlanCache;
class Material;
class PipelineVariantCache;
class MaterialSystem;
class ViewRegistry;
enum class DepthUnderDrawKind : uint8_t; // CascadeShadowCache.h

// Cascade depth passes mark each slice they did not fully draw (publish gates, missing GPU content, the
// empty-slice walk-skip); the cascade declare consumes the mark on the next frame. The exec of frame N
// ends before the declare of N+1; the mutex covers the parallel record workers of one exec.
class DepthUnderDrawTracker
{
  public:
    // A slice keeps the highest kind marked on it: MissedDraws outranks EmptySlice.
    void Mark(uint32_t viewId, uint8_t passType, uint32_t sliceIndex, DepthUnderDrawKind kind);
    // None when the slice has no mark.
    DepthUnderDrawKind Consume(uint32_t viewId, uint8_t passType, uint32_t sliceIndex);
    // Non-consuming probe for the motion round-robin plan phase, which needs
    // every slot's would-be dirty cause BEFORE the declare sites Consume.
    DepthUnderDrawKind Peek(uint32_t viewId, uint8_t passType, uint32_t sliceIndex) const;
    void Reset()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        m_Marks.Clear();
    }

  private:
    static uint64_t Key(uint32_t viewId, uint8_t passType, uint32_t sliceIndex)
    {
        return (static_cast<uint64_t>(viewId) << 32) |
               (static_cast<uint64_t>(passType) << 24) | (sliceIndex & 0xFFFFFFu);
    }
    mutable std::mutex m_Mutex;
    FlatMap<uint64_t, DepthUnderDrawKind> m_Marks;
};

// The complete dependency surface of the depth-draw executor, resolved as
// references/pointers into RenderServices-owned subsystems. Built fresh at EXEC
// time by RenderServices::MakeDepthDrawServices() and consumed synchronously
// within a single RecordDepthOnlyPass call; never stored across frames. CullMode
// is the set-once debug rasterizer override the executor formerly reached for as
// m_CullMode — carried by value so no getter joins the RenderServices surface.
struct DepthDrawServices
{
    WorldDrawBuilder&                DrawBuilder;
    ViewRegistry&                    Views;
    Rendering::GPUScene*             Scene;
    Rendering::MeshGPURegistry&      Meshes;
    Rendering::GPUDrawStreamBuilder* Streams;
    MaterialSystem&                  Materials;
    Rendering::IDevice*              Device;
    Rendering::CullModeFlags         CullMode;
    // The view's base winding (the set-once debug rasterizer override). Even
    // segments draw with this; mirrored (parity-1) segments draw flipped.
    Rendering::FrontFace             FrontFace;
    // Draw consolidation: meshIndex -> pool-group id (MeshPoolGroupPlan).
    // Non-empty = the scatter published this frame's ranges keyed by group, so
    // the recorder issues ONE indirect draw per (classKey, group) and looks
    // ranges up by group id. Empty = the per-bucket path.
    std::span<const uint32_t>        MeshPoolGroups;
    // Exec→declare under-draw feedback sink (see DepthUnderDrawTracker). Owned
    // by RenderServices; may be null in granular tests that never cache.
    DepthUnderDrawTracker*           UnderDraw = nullptr;
    // Compatibility profile marker AND data source: non-null means the device
    // has no buffer_device_address, so each entity batch replays this frame's
    // CPU-built instance list as one direct instanced draw instead of issuing
    // one DrawIndexedIndirectCount per scatter-published range. Null on the
    // GPU-driven path.
    const CpuDrawStreamBuilder*      CpuDrawStream = nullptr;
    // The kept draw plans (DepthDrawPlanCache), owned by RenderServices; null keeps no plan. A pass keeps its plan
    // when its declaration acquired a slot and the device draws on the GPU-driven path.
    DepthDrawPlanCache*              Plans = nullptr;
    // MeshPoolGroupPlan's walk count: it moves when the MeshPoolGroups mapping can change.
    uint64_t                         MeshPoolGroupWalks = 0;
};

// Which depth pipeline ONE draw segment takes. The crossfade rule lives here
// rather than inline in the recorder because it is the load-bearing half of
// phase parity: a fading tail must reach the same dither the colour pass runs,
// and the shared minimal depth VS emits no fade code, so it cannot serve one.
struct DepthSegmentPipelineChoice
{
    Rendering::MaterialKeyword Keywords{};
    // The material-independent shared depth pipeline (no fragment stage, keeps
    // early-Z, collapses N pipeline binds to 1).
    bool UseSharedDepth = false;
    // A composed fragment stage is present, so the pipeline reflects the
    // material's own descriptor sets and the binder must derive the set count
    // from the variant meta instead of assuming the vertex-only set 0.
    bool ComposesFragment = false;
};

// `headKeywords` / `headUsesSharedDepth` / `headComposesFragment` describe the
// pass's non-fading draws (Instanced, plus DepthOnlyFragment for a Mask material
// or a parallax material's depth-offset prepass, with ParallaxDepthOffset for the
// latter, or DepthOnlyTransmissionColor for the glass tint pass, or MotionVectors
// for the deforming-motion producer).
inline DepthSegmentPipelineChoice ChooseDepthSegmentPipeline(
    Rendering::MaterialKeyword headKeywords, bool headUsesSharedDepth,
    bool headComposesFragment, bool crossfading)
{
    DepthSegmentPipelineChoice choice{};
    if (!crossfading)
    {
        choice.Keywords         = headKeywords;
        choice.UseSharedDepth   = headUsesSharedDepth;
        choice.ComposesFragment = headComposesFragment;
        return choice;
    }
    // A motion tail dithers with the same call the prepass tail dithers with,
    // but it must not pick up DepthOnlyFragment on the way: that keyword and
    // MotionVectors are two different attachment shapes, both claiming the
    // single output at location 0, and the adapter refuses the pair by name.
    // The motion fragment already IS a coverage fragment.
    const bool motion = Rendering::HasKeyword(headKeywords,
                                              Rendering::MaterialKeyword::MotionVectors);
    choice.Keywords = headKeywords | Rendering::MaterialKeyword::LodCrossfade;
    if (!motion)
        choice.Keywords |= Rendering::MaterialKeyword::DepthOnlyFragment;
    choice.UseSharedDepth   = false;
    choice.ComposesFragment = true;
    return choice;
}

// The depth/shadow layout of a head whose stages read only position, UV0 and skinning: the shared depth
// pipeline and every per-material head that adds no stream. Tangent, colour and UV1..7 are stripped whatever
// the mesh owns, so a mesh whose source happens to carry tangents keeps one shared depth pipeline.
inline Rendering::VertexAttributeFlags StrippedDepthVertexFlags(Rendering::VertexAttributeFlags flags)
{
    using Rendering::VertexAttributeFlags;
    return flags & ~(VertexAttributeFlags::HasTangent | VertexAttributeFlags::HasColor | VertexAttributeFlags::HasUV1 |
                     VertexAttributeFlags::HasUV2 | VertexAttributeFlags::HasUV3 | VertexAttributeFlags::HasUV4 |
                     VertexAttributeFlags::HasUV5 | VertexAttributeFlags::HasUV6 | VertexAttributeFlags::HasUV7);
}

// The pass keywords every entity depth head starts from. The recorder fetches instances through the
// instanced path in both draw streams, so a head without Instanced reads the wrong push constants.
inline constexpr Rendering::MaterialKeyword kEntityDepthPassKeywords = Rendering::MaterialKeyword::Instanced;

// The pass keywords a forward producer's camera-prepass head starts from: Instanced when the view's
// world pass draws instanced, else none. The head's vertex stage is then the colour draw's own.
inline Rendering::MaterialKeyword ForwardProducerPrepassKeywords(
    const std::optional<Rendering::MaterialKeyword>& worldPassKeywords)
{
    return worldPassKeywords && Rendering::HasKeyword(*worldPassKeywords, Rendering::MaterialKeyword::Instanced)
               ? Rendering::MaterialKeyword::Instanced
               : Rendering::MaterialKeyword::None;
}

// Whether a depth draw of a material reads the mesh's vertex colour. A Mask
// material's coverage fragment (the camera prepass, the shadow families, the
// deforming-motion pass) discards on the surface's opacity against the colour
// pass's own cutoff, and that opacity carries vertex alpha whenever the colour
// pass reads vertex colour. The two passes must therefore see the same Color
// stream: without it the depth pass keeps fragments the colour pass discards,
// so the prepass writes depth over a cut-out area that then shows the clear
// colour, and the cut-out area casts a shadow. Every other depth draw decides
// coverage without evaluating the surface (no fragment stage, the crossfade
// dither alone, or the glass tint's transmission colour), so it keeps the
// stripped layout and its cheaper variant. DepthHeadVertexFlags applies it and
// takes the Color stream from the colour pass's layout (BoundStreamVertexFlags),
// which already has none for a material that ignores vertex colour.
inline bool DepthPassReadsVertexColor(DepthPassType passType, MaterialAlphaMode alphaMode)
{
    return alphaMode == MaterialAlphaMode::Mask && passType != DepthPassType::TransmittanceCascade;
}

// The name a depth pass reports under in the draw attribution log and the indirect-slot tally.
inline const char* DepthPassTag(DepthPassType passType)
{
    switch (passType)
    {
    case DepthPassType::ShadowCascade:        return "depth-cascade";
    case DepthPassType::AreaShadow:           return "depth-area";
    case DepthPassType::SpotShadow:           return "depth-spot";
    case DepthPassType::PointShadow:          return "depth-point";
    case DepthPassType::TransmittanceCascade: return "depth-tint";
    case DepthPassType::DeformationMotion:    return "deformation-motion";
    case DepthPassType::Prepass:              return "depth-prepass";
    case DepthPassType::Count:                break;
    }
    return "depth-unknown";
}

// The vertex layout one depth head draws with. The rule: a depth or shadow draw's layout carries every
// stream its stages read, and the draw binds exactly those streams. The depth pass's stripped layout
// (position, UV0, skinning) serves a head whose stages read nothing more; a head that reads more adds
// the stream here:
// - A vertex-modified material (`vertexModified`) draws with the colour pass's layout
//   (`colorPassVertexFlags`, BoundStreamVertexFlags). Its modifier runs in every depth pass and may
//   read any stream the colour pass binds, as the tree package's wind reads its per-leaf seed from UV1;
//   a head that read a stream's default instead would place the vertex somewhere the colour pass does
//   not, and its depth and shadow would part from the visible surface.
// - A head whose coverage reads vertex colour (`coverageReadsVertexColor`, DepthPassReadsVertexColor)
//   keeps the colour stream when the colour pass has one. A Mask material's coverage fragment discards
//   on the same opacity the colour pass discards on, vertex alpha included; a head that read the
//   stream's default (opaque white) would keep the fragments the colour pass cuts away. The colour
//   pass's layout has no colour stream when the mesh has none bound or the material ignores vertex
//   colour, and the head then reads none either.
// - The prepass head writing a parallax material's relief depth (ParallaxDepthOffset) keeps the tangent
//   when the colour pass has one. That head marches from the tangent frame the colour pass marches from
//   or reads the hit in; a frame built from the screen derivatives alone points a hair away, which moves
//   the hit across a relief edge.
// A forward contributor's camera-prepass head (CBT terrain, terrain grass) needs no call: it draws with its
// colour draw's layout (DrawCommand::VertexFlags), which is what this rule gives a vertex-modified head, and,
// where the producer pins the colour pipeline, with that pipeline's vertex input. Its vertex stage fetches
// the geometry from set-2 buffers, so what makes the head bind that geometry is the set count
// (DepthOnlyPipelineSetCount, below), not the layout.
inline Rendering::VertexAttributeFlags DepthHeadVertexFlags(Rendering::VertexAttributeFlags depthVertexFlags,
                                                            Rendering::VertexAttributeFlags colorPassVertexFlags,
                                                            bool vertexModified,
                                                            bool coverageReadsVertexColor,
                                                            Rendering::MaterialKeyword headKeywords)
{
    if (vertexModified)
        return colorPassVertexFlags;
    Rendering::VertexAttributeFlags flags = depthVertexFlags;
    if (coverageReadsVertexColor)
        flags |= colorPassVertexFlags & Rendering::VertexAttributeFlags::HasColor;
    const bool reliefHead = Rendering::HasKeyword(headKeywords, Rendering::MaterialKeyword::ParallaxDepthOffset);
    if (reliefHead && Rendering::HasFlag(colorPassVertexFlags, Rendering::VertexAttributeFlags::HasTangent))
        flags |= Rendering::VertexAttributeFlags::HasTangent;
    return flags;
}

// The descriptor-set half of the rule above: a depth pipeline with no fragment stage declares the
// descriptor sets up to the highest one its vertex stage reads (set 0 alone for a mesh material), and
// the binder binds exactly those. A vertex modifier that fetches its geometry from set-2 buffers (CBT
// terrain, terrain grass) needs them in the layout, or the pipeline does not translate on Metal and
// reads unbound descriptors on Vulkan. Returns one past the highest set the vertex stage reads (0 when
// it reads none).
inline uint32_t DepthOnlyPipelineSetCount(const Rendering::ShaderMeta& meta)
{
    uint32_t count = 0;
    for (const auto& set : meta.Sets)
    {
        for (const auto& binding : set.Bindings)
        {
            if ((binding.StagesMask & Rendering::ShaderMetaStage::kVertex) != 0u && set.Set + 1u > count)
                count = set.Set + 1u;
        }
    }
    return count;
}

// What a depth pipeline with no fragment stage declares under the compatibility profile: the sets
// DepthOnlyPipelineSetCount names, each holding only the bindings its vertex stage reads. A
// variant composed from a lit material's keywords reflects the fragment's shadow arrays and IBL
// cubes in set 0, and WebGPU validates every entry of a bind group against its layout whether a
// stage reads it or not, so a fragment-less draw that declared them would have to bind a texture
// of each one's exact shape from passes that provide none (the camera prepass). Set 1 stays whole:
// its layout is the material texture set's, patched in by the pipeline, and the binder recognizes
// it by its binding 0. The binder walks this meta and the pipeline interns its layouts from it, so
// the set it builds is the set the pipeline declares.
inline Rendering::ShaderMeta CompatVertexStageDepthMeta(const Rendering::ShaderMeta& meta)
{
    constexpr uint32_t kMaterialTextureSet = 1u;
    const uint32_t setCount = DepthOnlyPipelineSetCount(meta);
    Rendering::ShaderMeta out = meta;
    std::erase_if(out.Sets, [setCount](const Rendering::DescriptorSetMeta& set) { return set.Set >= setCount; });
    for (Rendering::DescriptorSetMeta& set : out.Sets)
    {
        if (set.Set == kMaterialTextureSet)
            continue;
        std::erase_if(set.Bindings, [](const Rendering::DescriptorBindingMeta& binding) {
            return (binding.StagesMask & Rendering::ShaderMetaStage::kVertex) == 0u;
        });
        Rendering::FinalizeSetLayout(set);
    }
    return out;
}

// The contributor depth commands that one depth pass of a view draws. Only phase A draws them: phase B redraws only
// the batches that the occlusion test revealed. A static-class pass (`drawnCasterClass` Static) draws none, so a
// kept static layer never holds a contributor's depth.
std::span<const DrawCommand> ContributorDepthCommands(
    const ViewRegistry& views, Rendering::ViewId viewId, DepthPassType passType,
    Rendering::GPUDrawStreamBuilder::SlicePhase phase,
    std::optional<Rendering::GPUDrawStreamBuilder::CasterClass> drawnCasterClass);

// The heads of the view's ForwardDrawDepth::PrepassNonOccluding draws this frame: what the
// non-occluding prepass draws after DepthResolve, or the camera prepass when none was declared.
std::span<const DrawCommand> NonOccludingPrepassHeads(const ViewRegistry& views, Rendering::ViewId viewId);

// Whether a depth pass ever draws a crossfading tail. Only a camera slice
// publishes a tail block (GPUDrawStreamBuilder's sliceCrossfades: the Color table
// at cascade None), so the camera prepass and the deforming-motion pass draw
// tails; every light-space pass (the shadow families and the glass tint cascade)
// draws heads alone. A tail of the tint pass has no composable variant at all:
// ChooseDepthSegmentPipeline would add DepthOnlyFragment, which declares no
// colour output, to a head whose fragment writes the tint.
inline bool DepthPassDrawsCrossfadeTails(DepthPassType passType)
{
    return passType == DepthPassType::Prepass || passType == DepthPassType::DeformationMotion;
}

// Whether a depth pass draws a material at all. Blend writes no depth anywhere.
// The opaque depth passes peel glass (keeps the post-opaque grab and
// ge_sceneDepth opaque-only, and glass casts no hard shadow); the
// TransmittanceCascade pass is the inverse, drawing ONLY glass into the tint
// array. Same per-cascade cull streams either way.
enum class DepthPassMaterialFilter : uint8_t
{
    Draws,
    AlphaBlend,
    Transmission,
};

inline DepthPassMaterialFilter FilterDepthPassMaterial(DepthPassType passType,
                                                       MaterialAlphaMode alphaMode,
                                                       bool transmissive)
{
    if (alphaMode == MaterialAlphaMode::Blend)
        return DepthPassMaterialFilter::AlphaBlend;
    if (transmissive != (passType == DepthPassType::TransmittanceCascade))
        return DepthPassMaterialFilter::Transmission;
    return DepthPassMaterialFilter::Draws;
}

// The pipeline a pass draws one material's non-fading (head) segments with.
// A crossfading tail derives from it through ChooseDepthSegmentPipeline.
//
// The motion key carries the pass keyword and nothing from the shading path.
// The variant cache's attachment-count warning reads the KEY rather than the
// composed defines, so a motion key that had picked up the reflection G-buffer
// keyword would report a correct one-attachment variant as under-attached; and
// the coverage keyword the prepass adds for a Mask material is a different
// attachment shape the adapter refuses by name. Neither can reach the key from
// here: `passKeywords` is the pass's own Instanced narrowing. The motion
// variant always composes a fragment stage: it exports the payload, and on a
// masked material it runs the prepass's own cutoff first (the alpha test rides
// the material's own key).
//
// `sharedDepthOffered`: the pass may draw on the material-independent shared
// depth pipeline (the shadow families and the camera prepass unless disabled;
// never under the compatibility profile). The shared
// pipeline has no fragment stage and no modifier, so a Mask material, one whose
// modifier runs in the pass (`runsVertexModifier`, DepthPassRunsVertexModifier),
// the motion pass and the tint pass all take the per-material variant.
//
// `writesReliefDepth` (WritesReliefDepth): the camera prepass head composes the fragment that writes the relief's depth
// (DepthOnlyFragment | ParallaxDepthOffset), and so does a directional cascade head when `shadesAlongRay` (with
// DirectionalCascade). Every other head casts the flat polygon; the compatibility profile never writes the depth.
// A depth pass runs the material's vertex modifier in the camera prepass or where MaterialDeformsVertices holds. A far
// quad is masked, so each of its depth heads runs its own program and modifier.
inline bool DepthPassRunsVertexModifier(DepthPassType passType, bool hasVertexModifier, bool deformsVertices)
{
    return passType == DepthPassType::Prepass ? hasVertexModifier : deformsVertices;
}

inline DepthSegmentPipelineChoice ChooseDepthHeadPipeline(
    Rendering::MaterialKeyword passKeywords, DepthPassType passType, bool alphaTest,
    bool runsVertexModifier, bool sharedDepthOffered, bool writesReliefDepth, bool shadesAlongRay)
{
    const bool motion = passType == DepthPassType::DeformationMotion;
    const bool tint = passType == DepthPassType::TransmittanceCascade;
    const bool cascadeAlongRay = shadesAlongRay && passType == DepthPassType::ShadowCascade;
    const bool depthOffset = writesReliefDepth && (passType == DepthPassType::Prepass || cascadeAlongRay) &&
                             !Rendering::IsCompatShaderProfile();
    DepthSegmentPipelineChoice choice{};
    choice.Keywords = passKeywords & ~Rendering::MaterialKeyword::ParallaxDepthOffset;
    if (motion)
        choice.Keywords |= Rendering::MaterialKeyword::MotionVectors;
    else if (tint)
        choice.Keywords |= Rendering::MaterialKeyword::DepthOnlyTransmissionColor;
    else if (alphaTest || depthOffset)
        choice.Keywords |= Rendering::MaterialKeyword::DepthOnlyFragment;
    if (depthOffset)
        choice.Keywords |= Rendering::MaterialKeyword::ParallaxDepthOffset;
    if (depthOffset && cascadeAlongRay)
        choice.Keywords |= Rendering::MaterialKeyword::DirectionalCascade;
    choice.ComposesFragment = motion || tint || alphaTest || depthOffset;
    choice.UseSharedDepth =
        sharedDepthOffered && !motion && !tint && !alphaTest && !runsVertexModifier && !depthOffset;
    return choice;
}

// True when the camera prepass head of `material` runs a fragment stage: a Mask cutoff, or the relief's
// depth. The rule is the one that ChooseEntityDepthHead applies. The prepass draws these heads after its
// occluders, and the batch keys keep them in a span of their own (WorldDrawBuilder::KeySpan::FragmentDepth).
bool PrepassHeadRunsFragmentStage(const Material& material);

// True when the directional cascade head of `material` runs a fragment stage (a Mask cutoff, or relief depth along the ray).
// The shadow passes draw these heads last, from WorldDrawBuilder::KeySpan::CasterFragmentDepth. The area, spot and
// point heads of a relief surface also draw late; their depth does not change.
bool CasterHeadRunsFragmentStage(const Material& material);

// The key of a depth pass's per-pass descriptor set: PassType in the high 16 bits, SliceIndex in
// the low bits, for every pass type. Two passes of one type in one view that bind different
// cameras must carry different SliceIndex values.
inline uint32_t DepthPassInstanceIndex(const DepthOnlyPassParamsRG& params)
{
    assert(params.SliceIndex < (1u << 16));
    return (static_cast<uint32_t>(params.PassType) << 16) | params.SliceIndex;
}

// Whether a Mask head's color draw may test Equal against the prepass's depth: a prepass wrote it, the material tests
// depth and the prepass writes its coverage at the polygon's depth. Equal does not sample the depth, so a writable
// attachment is no bar. The draw also needs PrepassDrawsMaskHead this frame; other draws test nearer-or-equal.
inline bool ColorTestsPrepassCoverage(Rendering::MaterialKeyword materialKeywords, MaterialAlphaMode alphaMode,
                                      ReliefDepthSource source, bool depthTested)
{
    using Rendering::MaterialKeyword;
    if (source == ReliefDepthSource::NoPrepass || !depthTested || alphaMode != MaterialAlphaMode::Mask ||
        !Rendering::HasKeyword(materialKeywords, MaterialKeyword::AlphaTest) || Rendering::IsCompatShaderProfile())
        return false;
    const bool transmissive = Rendering::HasKeyword(materialKeywords, MaterialKeyword::Transmission);
    if (FilterDepthPassMaterial(DepthPassType::Prepass, alphaMode, transmissive) != DepthPassMaterialFilter::Draws)
        return false;
    // A relief head writes another depth than the polygon's.
    const DepthSegmentPipelineChoice head =
        ChooseDepthHeadPipeline(kEntityDepthPassKeywords, DepthPassType::Prepass, /*alphaTest=*/true,
                                /*runsVertexModifier=*/false, /*sharedDepthOffered=*/false,
                                WritesReliefDepth(materialKeywords), /*shadesAlongRay=*/false);
    return !head.UseSharedDepth && head.Keywords == (kEntityDepthPassKeywords | MaterialKeyword::DepthOnlyFragment);
}

// The pipeline one entity batch's head draws with in a depth pass: the choice and the vertex layouts the
// recorder binds. The recorder and PrepassDrawsMaskHead both take it from here.
struct EntityDepthHead
{
    DepthSegmentPipelineChoice Choice;
    Rendering::VertexAttributeFlags DepthVertexFlags{}; // the stripped layout, which the shared pipeline reads
    Rendering::VertexAttributeFlags DrawVertexFlags{};  // the layout the head's own program reads
};
EntityDepthHead ChooseEntityDepthHead(const Material& material, const Rendering::MeshGPUEntry& entry,
                                      const Rendering::MeshGPUEntryBindings& bindings, DepthPassType passType,
                                      Rendering::MaterialKeyword passKeywords, bool cpuDrawStream);

// Whether the camera prepass draws this Mask head this frame with the given winding: its own program is
// published and its pipeline is built for the prepass's formats. Requests what is missing, as the
// prepass's own draw would.
bool PrepassDrawsMaskHead(const Material& material, const Rendering::MeshGPUEntry& entry,
                          const Rendering::MeshGPUEntryBindings& bindings,
                          const Rendering::PipelineFormatKey& prepassFormats, Rendering::FrontFace winding,
                          PipelineVariantCache& variants);

// The formats the camera prepass records with: its one attachment is the depth (AddWorldDepthPrepassForView).
// None for a depth whose format the declaration does not know (a formatless import).
std::optional<Rendering::PipelineFormatKey> CameraPrepassFormatKey(Rendering::TextureFormat depthFormat,
                                                                   uint32_t sampleCount);

// One entity batch in the ids MaskHeadsTestingPrepassCoverage writes.
uint64_t MaskHeadId(uint32_t materialIndex, uint32_t meshIndex);

// The Mask heads of a view whose color draw tests Equal against the prepass's depth this frame: the decision
// takes them (ColorTestsPrepassCoverage) and the prepass draws them with `winding` (PrepassDrawsMaskHead).
// Writes their ids into `heads`, which holds one slot for each key, and returns the written ids sorted.
std::span<const uint64_t> MaskHeadsTestingPrepassCoverage(std::span<const WorldDrawBuilder::BatchKey> keys,
                                                          ReliefDepthSource source,
                                                          const Rendering::MeshGPURegistry& meshes,
                                                          PipelineVariantCache& variants,
                                                          const Rendering::PipelineFormatKey& prepassFormats,
                                                          Rendering::FrontFace winding, std::span<uint64_t> heads);

// The camera prepass may draw eligible heads on the shared depth pipeline
// (GE_PREPASS_SHARED_DEPTH=0 disables it for triage).
bool PrepassSharedDepthEnabled();

// True when `passType` may draw a head on the shared depth pipeline: each shadow pass, and the camera prepass
// when enabled, for any depth layout (the pipeline takes the form of the layout, SharedDepthFormOf). Never on the
// CPU draw stream. The recorder and the prewarm both read it.
bool DepthPassOffersSharedDepth(DepthPassType passType, bool cpuDrawStream);

// The keys that one depth pass walks: `First`, the contributors, then `AfterContributors` (the fragment-stage heads of
// the prepass and the shadow passes). A light-space pass walks only the groups with a caster, as its GPU cull does;
// the tint pass on the CPU draw stream walks every key, because it draws the camera's glass.
struct DepthPassKeys
{
    std::span<const WorldDrawBuilder::BatchKey> First;
    std::span<const WorldDrawBuilder::BatchKey> AfterContributors;
    // WorldDrawBuilder::GetSpanRevision of each list; 0 for a list that is no key span (the CPU tint pass).
    uint64_t FirstRevision = 0;
    uint64_t AfterContributorsRevision = 0;
};
DepthPassKeys DepthPassKeysOf(const WorldDrawBuilder& builder, Rendering::ViewId viewId, DepthPassType passType,
                              bool cpuDrawStream);

// About how many draws RecordDepthOnlyPass records for `params`, as the declaration knows it: the batches of the plan
// that the slot built last, else the keys that a build walks, and the contributors. 0 for a shadow slice that the pass
// skips. The non-occluding heads that the camera prepass draws when no pass of their own exists are not in the count:
// that pass is declared after it. RGPassBuilder::AllowRecordOnWorker takes the count.
uint32_t DepthPassDrawCount(const DepthOnlyPassParamsRG& params, const DepthDrawServices& services);

// Record the depth/shadow draws for one declared depth-only pass. params arrives
// by value (moved from the exec lambda); the services bundle by const-ref.
void RecordDepthOnlyPass(Rendering::RenderGraph::RGContext& c,
                         DepthOnlyPassParamsRG params,
                         const DepthDrawServices& services);

} // namespace Engine::Renderer
} // namespace GameEngine
