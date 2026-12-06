#pragma once

#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"

#include <cstdint>
#include <span>
#include <string>

namespace GameEngine::Rendering::RenderGraph
{

// Shared fullscreen pass: AddFullscreenPass records the pipeline variant, a transient descriptor set, the
// texture and buffer bindings, the viewport and scissor and Draw(3, 1), and declares the pass. The caller
// interns the pipeline, seeded from MakeFullscreenPipelineDesc.

// One sampled-texture input. Resolution order at record time:
//   1. Texture (graph) — declared Read(Sampled) at build; if its physical
//      resolves invalid: skip the draw when Required, else bind Fallback.
//   2. RawTexture — feature-owned physical bound descriptor-direct (its
//      layout contract is the owner's problem, e.g. via MarkOutput).
//   3. Fallback (+ FallbackSampler when set) — dummy so the binding is
//      always valid; if nothing resolves, the draw is skipped.
struct RGFullscreenTextureInput
{
    uint32_t Binding = 0;
    RGTexture Texture{};
    TextureHandle RawTexture{};
    TextureHandle Fallback{};
    SamplerHandle Sampler{};
    SamplerHandle FallbackSampler{}; // invalid => Sampler
    bool Required = false;
};

// One UBO/SSBO input at an offset — RGFrame::AllocUpload allocations bind
// directly. `Declare` (optional) adds a graph Read so a graph-produced buffer
// orders/barriers correctly; the binding itself always uses {Buffer, Offset}.
struct RGFullscreenBufferInput
{
    uint32_t Binding = 0;
    BufferHandle Buffer{};
    uint64_t Offset = 0;
    uint64_t Size = 0;
    bool IsStorage = false;
    RGBuffer Declare{};
};

struct RGFullscreenDesc
{
    const char* Name = nullptr;
    int32_t Phase = 0;
    // Pre-interned by the caller (variant-resolved via GetOrCreatePipelineVariant
    // at record). The caller picks the MSAA-resolve fork where a source can be
    // multisampled — it already knows at declare.
    GraphicsPipelineId Pipeline{};
    // The set 0 layout of Pipeline. The caller keeps it until the frame executes; the pass keeps only the pointer.
    // A null layout is refused at declare: an error names the pass, and the returned pass is invalid.
    const DescriptorSetLayoutDesc* Layout = nullptr;
    std::span<const RGFullscreenTextureInput> Textures{};
    std::span<const RGFullscreenBufferInput> Buffers{};
    RGTexture Target{};
    // Color attachment 1, with Ops and the size of Target. Invalid = one output.
    RGTexture SecondTarget{};
    RGAttachmentOps Ops{}; // Load for blend-composite, DontCare for overwrite
    // Viewport/scissor. 0 => the Target's RGResourceDesc dimensions; pass the
    // view's render size explicitly when the physical target is larger (view
    // rects, letterboxing).
    uint32_t Width = 0;
    uint32_t Height = 0;
};

// Declares the reads/attachment and records the canonical fullscreen body.
// Capacity: at most kMaxFullscreenTextureInputs/kMaxFullscreenBufferInputs
// inputs — the exec lambda copies the spans into fixed arrays. The buffer cap is
// the widest caller's need: the ocean's underwater overlay with shadowed god rays
// binds params, shadow data, the view's ViewParams, ribbons, materials and the view's ExposureHistory. A
// caller that collects its inputs in a local array sizes it from these constants.
// A declaration over either cap is refused: no pass is added, an error names the
// pass and the cap, and the returned pass is invalid.
inline constexpr uint32_t kMaxFullscreenTextureInputs = 20;
inline constexpr uint32_t kMaxFullscreenBufferInputs = 6;
RGPass AddFullscreenPass(RGFrame& frame, const RGFullscreenDesc& desc);

// The self-read snapshot: copies `source` into `dest` so a composite pass can read the scene while writing it.
// Picks `msaaPipeline` and `msaaLayout` for a multisampled source, else `pipeline` and `layout` (set 0: one
// combined-image-sampler at binding 0). The pass keeps the picked pointer until the frame executes; null is refused.
RGPass AddCopyPass(RGFrame& frame, RGTexture source, RGTexture dest, const char* name,
                   int32_t phase, GraphicsPipelineId pipeline, GraphicsPipelineId msaaPipeline,
                   const DescriptorSetLayoutDesc* layout, const DescriptorSetLayoutDesc* msaaLayout,
                   SamplerHandle sampler, uint32_t width = 0, uint32_t height = 0);

/// A fullscreen pipeline from a shader package with a "vs" and an "fs" stage, on canonical fullscreen state, with a
/// set 0 layout of `bindings` shaped by the package's reflection. When the package does not load or lacks a stage:
/// false, both outputs untouched, the reason in `outError` (if not null). The names must outlive the descs.
bool LoadFullscreenPipelineDesc(const char* package, ShaderSourceKind kind, const char* pipelineName,
                                const char* layoutName, std::span<const DescriptorBinding> bindings,
                                DescriptorSetLayoutDesc& outLayout, PipelineDesc& outPipeline, std::string* outError);

// The non-MSAA pipeline for AddCopyPass: the stock copy program
// (Shaders/copy.shaderpkg) on canonical fullscreen state, with its set 0 layout
// (one combined-image-sampler at binding 0) written to `outLayout`. Returns
// false and leaves both outputs untouched when the package is missing. The
// names are borrowed, not copied, so they must outlive the descs.
bool LoadCopyPipelineDesc(ShaderSourceKind kind, const char* pipelineName, const char* layoutName,
                          DescriptorSetLayoutDesc& outLayout, PipelineDesc& outPipeline);

// Canonical fullscreen pipeline state: fullscreen-triangle vertex fetch (no
// vertex buffers), depth off, cull none, dynamic viewport/scissor, 1 sample.
// The caller fills shaders/layout/blend, then interns via
// PipelineDescTranslator::InternGraphics.
PipelineDesc MakeFullscreenPipelineDesc(const char* debugName);

} // namespace GameEngine::Rendering::RenderGraph
